# VA-API decoder design

> See the [surface and decoder implementation review](va-surface-and-decoder-review.md)
> for the proposed refactor of the working MPEG-2 paths. It supersedes the
> weak writer pointer and backend dispatch sketches below.

This is a design proposal for a decode-only VA-API driver built on the RM
and NVDEC work in this repository. The former compatibility tester was the
experimental basis and has been removed; the current driver and its tests are
the working implementation. The first working VA-API path decoded progressive
MPEG-2 on modern NVDEC and exported the reconstruction directly as NV12. See
the [FFmpeg hardware check](#ffmpeg-hardware-check). Other codecs and the
asynchronous scheduler below describe the design evolution.

**The display owns memory mappings. Each decoder owns a submission channel.
Surfaces own image storage. Decoders own separate auxiliary storage.**
A surface remembers its last decoder through a weak pointer. Destroying that
decoder clears the association and leaves the image usable.

```text
VADisplay
└── nv_driver
    ├── nv_device ── RM client, device, subdevice, shared GPU mappings
    │   └── optional copy channel
    ├── configs
    ├── contexts
    │   ├── H.264 context ── NVDEC channel, scratch, aux, reusable job
    │   └── HEVC context  ── NVDEC channel, scratch, aux, reusable job
    ├── surfaces
    │   └── surface ── reconstruction, display and presentation storage, content state
    │             └╌╌╌ weak link to the last decoder
    ├── buffers
    └── images
```

The C sketches below describe internal types and ownership. They omit API
dispatch tables, individual firmware fields and error plumbing. A **pin**
keeps an object alive after its public ID is removed. A **borrowed** pointer
is usable only while the owner is alive and the stated lock or pin is held.

## Proposed source layout

This is the target library layout. Paths in the rest of this document link
to the current implementation. The former compatibility tester has been
removed; the RM tracer in `src/trace` shares the documented RM and NVDEC
protocols.

```text
src/
├── va/                      libva entry points and ID ownership
│   ├── driver.c  config.c  context.c  surface.c
│   ├── buffer.c  image.c  export.c
│   └── decode/              VA parameters to nv_picture
│       ├── h264.c  hevc.c  av1.c  vp9.c
│       └── mpeg2.c  mpeg4.c  vc1.c  vp8.c
├── video/                   shared decoder lifecycle and picture types
│   ├── decoder.{c,h}  surface.{c,h}  picture.h  mpeg2.h
│   ├── plan.{c,h}           select and stage surface storage
│   ├── submit.{c,h}         bind images for the decoder
│   └── presentation.{c,h}   display policy and DMA-BUF export
├── nvdec/                   engine-specific setup and submission
│   ├── nvdec.{c,h}  mspdec.{c,h}  copy.{c,h}  layout.{c,h}
│   ├── mpeg2_nvdec.{c,h}     single-engine NVDEC
│   ├── mpeg2_mspdec.{c,h}    split MSVLD/MSPDEC
│   ├── vc1_nvdec.{c,h}  vc1_mspdec.{c,h}
│   ├── h264.{c,h}  h264_nvdec.{c,h}  h264_mspdec.{c,h}
│   └── <codec>_<identifier>.{c,h}
├── rm/
│   ├── device.c  profile.c  memory.c
│   └── channel.c  fence.c  copy.c
├── drm/
│   └── device.c  dmabuf.c  format.c  layout.c
└── common/
    └── pool.c  log.c  stats.c
```

Keep each module's interface in an adjacent header. Only `va/` includes
libva types. Test fixture parsers and EGL checks live under `tests/` and the
trace tools under `src/trace`. The shared driver code consumes neither
GStreamer parser structs nor CUVID parameters.

### Shared picture representation

```text
FFmpeg / browser → VA buffers → va/decode/ ──┐
                                             ├→ nv_picture → nvdec/ → rm/
test fixture     → test stream parser ───────┘
```

The VA adapter resolves IDs, pins objects and translates parameters. The test
fixture path supplies equivalent references from its own frame pool. Both
populate the same codec-specific picture data. The adapter fills codec fields
in the embedded NVDEC descriptor. The hardware builder supplies layout,
address bindings and methods. For example, the HEVC adapter recovers a missing
RPS count from a slice while the test parser gets it from GStreamer. Both pass
the resulting count to one builder.

## Public objects and IDs

| VA object | Internal type and owner | Created by | Released by |
|---|---|---|---|
| Display driver data | `nv_driver` in `VADriverContext::pDriverData` | Driver init during `vaInitialize` | Driver termination during final `vaTerminate` |
| `VAConfigID` | Config pool owns `nv_config` | `vaCreateConfig` validates profile, entry point and attributes | `vaDestroyConfig`. Contexts keep a value copy of their settings |
| `VAContextID` | Context pool owns `nv_va_context` and its `nv_decoder` | `vaCreateContext` | `vaDestroyContext` drains jobs and clears weak links |
| `VASurfaceID` | Surface pool owns `nv_surface` | `vaCreateSurfaces` through either driver entry point | `vaDestroySurfaces` after contexts using the surfaces have been destroyed and remaining pins retire |
| `VABufferID` | Buffer pool owns `nv_va_buffer` | `vaCreateBuffer` or image creation | Client calls `vaDestroyBuffer` for ordinary buffers. Image destruction releases its own buffer |
| `VAImageID` | Image pool owns `nv_image` | `vaCreateImage` for readback | `vaDestroyImage` releases the image buffer |

Termination reclaims any remaining pool entries. See the
[libva API contracts](https://github.com/intel/libva/blob/master/va/va.h)
and [driver dispatch interface](https://github.com/intel/libva/blob/master/va/va_backend.h).

```c
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <va/va.h>

struct nv_object {
    uint32_t id;
    unsigned pins;
    bool closing;
};

struct nv_pool_entry {
    uint32_t id;
    struct nv_object *object;
};

struct nv_pool {
    struct nv_pool_entry *entries;
    uint32_t capacity, count;
    void (*destroy)(struct nv_object *);
};

enum nv_codec {
    NV_MPEG12, NV_MPEG4, NV_VC1, NV_H264, NV_HEVC, NV_VP8, NV_VP9, NV_AV1
};

struct nv_config {
    struct nv_object base;
    VAProfile profile;
    VAEntrypoint entrypoint;
    uint32_t rt_format;
    const nv_decoder_ops *decoder_ops;
};

struct nv_driver {
    pthread_mutex_t lock;
    pthread_cond_t idle;
    bool terminating;
    uint32_t next_id;
    struct nv_device *decode_device;
    struct nv_display_device *presentation;
    struct nv_pool configs, contexts, surfaces, buffers, images;
};
```

The driver initialises all five pools and destroys their entry arrays last.
Allocate objects separately so growing a pool never moves a live object.
Allocate each public ID from one monotonic 32-bit driver counter, reserving
invalid VA values and returning an error on exhaustion. IDs are never reused,
so stale public IDs cannot alias new objects. There is no decoder instance
counter.

Under the driver lock, look up and pin an object before dropping the lock.
Closing prevents new lookups. Remove the ID before releasing the pool's
ownership and defer final destruction until pins are gone. Run destructors
outside the lock. A failed multi-surface creation unwinds the entire batch.

## Device, memory and channels

```c
struct nv_device {
    struct rm_device *rm;
    const struct rm_profile *profile;
    int drm_fd;
    uint32_t virtual_memory;
    struct nv_channel *copy;
    pthread_mutex_t rm_lock;
};

struct nv_buffer {
    struct nv_device *device;
    uint32_t handle;
    uint64_t size, gpu_va;
    void *cpu, *map_base;
    size_t map_length;
    int import_fd;
    unsigned refs;
};

struct nv_region {
    struct nv_buffer *buffer;
    uint64_t offset, size;
};

struct nv_timeline {
    struct nv_region semaphore;
    uint64_t submitted, completed;
    unsigned refs;
};

struct nv_fence {
    struct nv_timeline *timeline;
    uint64_t value;
};

struct nv_channel {
    struct nv_device *device;
    uint32_t fifo, engine, error_dma, pb_virtual, token, put;
    struct nv_region pushbuffer, userd, notifier, doorbell;
    struct nv_timeline *timeline;
};
```

| Type or resource | Creation and ownership | Retirement |
|---|---|---|
| `nv_device`, `rm_device`, `rm_profile` | Driver opens the selected GPU once, owns the RM session and DRM fd, and retains the selected profile | Driver closes after all mappings and channels are gone. Duplicate any borrowed fd needed independently |
| RM virtual memory handle | Device creates `NV01_MEMORY_VIRTUAL` once before the first allocation | Free after the last channel and DMA mapping |
| `nv_buffer` | Device allocator creates an RM allocation or imports storage and maps it into GPU VA. CPU mapping is optional | Last reference unmaps CPU and GPU mappings, releases RM objects and closes owned fds |
| `nv_region` | Owner creates a bounded view into a buffer. Each owning region retains one buffer reference | Release the reference when the region is discarded, including when two regions share an allocation |
| `nv_channel` | Context creates one NVDEC channel. Device creates a copy channel on demand | Owning context or device drains and destroys it. Release engine, FIFO, notification objects, mappings and backing buffers in dependency order |
| `nv_timeline`, `nv_fence` | Channel creates a timeline. A submitted job records a value. Each retained fence holds a timeline reference | Drop completed fences when retired. Last reference releases semaphore storage even if the channel has already closed |

Move the fixed handles in [channel.c](../src/va/rm/channel.c) and codec tests to
a per-client allocator protected by `rm_lock`. Allocate unique handles across
channels, allocations and imports. Keep channel ABI selection in the
[RM profile layer](rm-portability.md). Retain the CPU mapping base and length
from [rm_mapping](../src/va/rm/memory.h) for unmapping. Complete any deferred TLB
invalidation before publishing a mapping for submission.

The [current channel setup](../src/va/rm/channel.c) passes the shared
virtual memory handle in `hObjectBuffer`. It leaves `hVASpace` and
`hContextShare` zero. The decoder and copy engine already share addresses.
Two simultaneous decoder channels still need testing. Keep GPU address
resolution behind a region-and-channel helper in case a profile needs
per-channel mappings. Sharing mappings provides no memory isolation between
contexts. Validate every client-derived range, pitch, index and offset.

See [GPU initialisation](gpu-initialization.md) and [RM calls](rm-kernel-api.md)
for the underlying objects and parameters.

### Presentation device and Optimus

```c
enum nv_output_mode { NV_NATIVE, NV_IMPORTED, NV_LINEAR_COPY };

struct nv_display_device {
    int drm_fd;
    bool same_gpu;
};
```

The driver owns the NVIDIA decode device. During initialisation it can
also record a presentation hint from the supplied DRM fd. Duplicate the fd
if retained, compare device identity rather than fd numbers and release the
duplicate on termination. A null presentation pointer means unknown.
Choose the output mode per surface and keep the exported layout stable.

| Input | Proposed behaviour | What remains unknown |
|---|---|---|
| NVIDIA DRM fd | Prefer the matching NVIDIA device and native tiled export | The client can still pass the DMA-BUF to Intel |
| NVIDIA DRM fd with `NVD_GPU` selecting a different card | Use the fd for presentation and the selected card for decoding | Verified between GK104 and GP106 on R470 |
| Intel DRM fd with `LIBVA_DRIVER_NAME=nvidia` | Use Intel as the presentation hint and select the NVIDIA decoder with `NVD_GPU` (verified on GK104 and GP106) | Forcing driver selection this way is a workaround. Test which clients pass the Intel fd through |
| No usable fd | Select NVIDIA explicitly or by the normal discovery rules | The eventual importer is unknown |
| Client-provided storage | Validate the actual allocation for direct decode and reference reads | The fd alone cannot establish layout compatibility |

`vaExportSurfaceHandle` supplies no destination GPU. A client can import the
same fd into multiple contexts. We cannot detect a failed Intel import from
the exporter or change a previously returned descriptor. Test an explicit
linear-output option for ambiguous cases before committing to an automatic
policy. The [existing copy channel](../src/va/nvdec/copy.c) establishes that GPU
detiling is possible on a tested setup. General Optimus selection remains open.

For linear output, allocate a separate presentation region on first export.
Keep references in native VRAM. Copy the current generation if necessary,
then update the same linear allocation on **every subsequent write** even
when the client exports only once. Include the copy in surface completion
and track its read of the native image.
Release the region with its surface after outstanding copies retire.

### Writable DMA-BUF exports

The driver accepts both `VA_EXPORT_SURFACE_WRITE_ONLY` and
`VA_EXPORT_SURFACE_READ_WRITE` using the same presentation plan as a
read-only export. [GStreamer](va-playback.md#gstreamer-12810-on-rtx-5070)
requests read/write access even when probing modifiers. The driver warns
once per process on the first successful writable export. A client write
can corrupt later pictures if the decoder still uses the image as a
reference. Writes to separate presentation storage do not update private
reconstruction.

The RM to NvKMS export path has no known way to restrict only the
importer's GPU mappings while retaining decoder writes. Consider forcing
separate presentation storage for writable exports in future. Account for
exports before first decode and preserve any previously published DMA-BUF
when separating reconstruction.

### Shared format database

```c
struct nv_plane_format {
    uint32_t drm_fourcc;
    uint8_t channels, bytes_per_channel, x_divisor, y_divisor;
};

struct nv_format {
    uint32_t drm_fourcc;
    uint8_t bit_depth, container_bits, plane_count;
    struct nv_plane_format planes[4];
};

struct nv_va_format {
    uint32_t va_fourcc, rt_format;
    const struct nv_format *format;
};
```

Use immutable tables with library lifetime. The VA table maps public
formats to shared DRM records. For NV12, Mesa on Intel uses R8 and GR88
for linear storage. NVIDIA EGL uses R8 and RG88 for block-linear storage
and for the tested R470 linear presentation paths. EGL on
GB205 rejected GR88 with EGL_BAD_MATCH and returned the expected UV bytes
with RG88. Round UV dimensions up after division by two on both axes. P010
and P012 use R16 and GR1616 with different valid bit counts. NV16/P208,
P210 and P212 retain full chroma height for 4:2:2. P212 uses the local guarded
DRM FourCC fallback matching NVIDIA's kernel driver. For 4:4:4, planar YUV444
(R8) and S416 (three R16 planes) are complemented by the native semiplanar
NV24/P410/P412 forms, which use an interleaved full-width chroma plane with its
own stride and guarded DRM/VA fallbacks matching NVIDIA's kernel driver. Keep
format geometry independent of the device-specific pitch, padded rows, offsets
and modifiers in `nv_layout`.

Use these records for capability queries, allocation, import validation,
image readback and both export layer arrangements. Filter the table by the
actual GPU, codec and operation before advertising a format.

At display creation, `nv_presentation_formats` maps each enabled codec's
chroma and bit depth to native semiplanar formats before combining their
bits in `rm_profile.surface_formats`. A 12-bit 4:2:0 codec cannot extend
another codec's 8-bit 4:4:4 capability to P412. The mask uses the order of
`nv_format_table()` and stays local to the process. VA profiles still check
their own codec limits, frontend and backend.

Native formats are available without a copy engine for direct presentation.
The copy backend adds YUV444 and S416 by splitting interleaved UV from
4:4:4 reconstruction. This requires non-pipelined block-linear transfers
and, for system memory destinations, SYSMEM. The planner checks actual
placement and layout again for each target. P016 remains a PRIME alias
for P012. NV21, NV61 and planar YUV420 have no decode conversion path.

## Surfaces and auxiliary storage

A surface ID identifies an image with fixed dimensions, format and usage
constraints. The context's render target list is a hint. A different context
can reuse a surface as a fresh target. Defer allocation until import, export
or decode establishes the first storage requirement.

Native semiplanar 4:4:4 surfaces share the block-linear decode, reference and
presentation allocation on the same GPU. Planar 4:4:4 surfaces keep a private
semiplanar reconstruction and use the copy engine to split UV into planar
presentation planes.

Each surface owns its requested FourCC, dimensions, usage and client modifier
list, plus three storage slots (`decode`, `display` and `presentation`).
Storage separates an immutable layout from placement. The layout carries the
exact plane pitches, offsets, padded rows, image kind, GOB height and DRM
modifier. Placement carries the memory kind, RM flags, alignment, exportability
and split-plane option. A storage also owns its completion fence. Private
layouts that cannot be described by a DRM modifier carry
`DRM_FORMAT_MOD_INVALID`; linear is the real modifier value zero.

The driver initialises a [presentation policy](../src/va/video/presentation.c)
once per display from the RM profile and the selected consumer. It is a hint,
not a complete list of the consumer's import capabilities: placement (local
VRAM, system memory or shared pages), NVIDIA layer naming, the preferred
default modifier for unconstrained or export-first surfaces, and the same-GPU
split-plane workaround. The eventual importer can be EGL, Vulkan or a display
plane with different format/modifier support, so the driver does not try to
enumerate it.

Modern NVDEC owns the exact block-linear modifier it writes, derived from the
decode device's DRM page kind, generation and sector layout. Its picture
descriptor can negotiate the GOB height over the supported range, so a client
or imported layout with a different height can still be written directly when
its references match. Kepler/MSPDEC uses private split-field storage that is
not DRM-representable and always needs a separate presentation allocation.
The decoder layout also records the exact modifier for representable private
reconstructions.

The [common planner](../src/va/video/plan.c) treats a fixed imported or
published presentation allocation as exact. Otherwise it builds candidates
from the surface's client modifier list, or from the hint default and linear
fallback when the list is empty. It asks the backend to plan each candidate:
direct decode/reference sharing requires the exact layout and placement to
match and references to remain compatible; otherwise the copy or MSPPP path
must support the source-to-destination layout pair. Reference storage stays in
local GPU memory unless the presentation allocation is directly compatible.
The layout layer derives tiling metadata from the modifier and padding from
the format and block height. Private copy reconstructions keep the
destination's padded plane geometry while preserving its logical height, so
surfaces with different logical sizes can still share reference layouts.

### Reconstruction, display and presentation

The [planner](../src/va/video/plan.c) tracks three roles. Each occupied slot
holds one storage reference. A role does not imply an extra allocation.

| Slot | Contents | Consumer |
|---|---|---|
| `decode` | Unmodified reconstruction | Prediction and co-located reference state |
| `display` | Optional second hardware output after codec processing | Presentation or detiling copy |
| `presentation` | Stable client-visible storage | DMA-BUF export |

A picture with one VA target normally uses its reconstruction as the visible
image. When the decoder requests a display image, only that image may share
presentation. For example, VC-1 range mapping writes the reconstruction
privately and the mapped image directly into a compatible presentation.
A linear consumer instead needs three allocations. The copy engine reads
the mapped image. For field pairs, the second submission must keep the
same storage in each role.

For a two-target picture such as AV1 film grain, the frontend can pin
`current_display_picture` with `nv_va_set_display_target` after establishing
the coded dimensions. The original target represents `current_frame`.
The clean target owns the reconstruction and its own presentation. The
second target owns the grained image and its presentation. Each target can
share storage with its own output independently. Reusing a former prediction
surface as a display target clears its obsolete reconstruction on commit.
Reference lookup only reads the reconstruction slot. Redisplaying the
grained image requires retaining the display target. The interface supports
these roles ahead of the VA AV1 codec implementation.

Both planning entry points honour an existing presentation first, otherwise
they try to share the visible output or propose a default. The backend
receives each proposed destination and specifies the required layouts and
conversion operations. Export rejects a private-only image that would need
late conversion. Planning performs no RM calls. All targets and references
are pinned and locked in address order. Staging keeps, allocates, shares or
drops each slot. Both client targets commit together after successful decode.
Failure releases provisional allocations and keeps the old slots. If submitted
work may have overwritten pixels, both targets are marked failed.

[Video surfaces](../src/va/video/surface.h) use one object by default.
Each storage owns its immutable allocation specification, including
the layout, memory properties and image kind. Native NVDEC shares the same
storage for decode and presentation. MSPDEC fields and cross-GPU NVDEC output
have private reconstruction storage and a separate presentation (block-linear
for same-GPU MSPPP, linear for cross-GPU output).
[Submission](../src/va/va/submit.c) borrows each layout under the surface lock.
[Export](../src/va/va/export.c) uses the presentation layout and duplicates its
cached PRIME fds. The final storage reference releases those fds, mappings,
any virtual reservation and the RM memory references.

`vaExportSurfaceHandle` describes P012 surfaces with the P016 FourCC and, for
composed exports, a P016 layer format. Firefox's VA-API importer accepts only
NV12, YV12, P010 and P016, while P012 and P016 share the same two-plane
16-bit MSB-aligned layout. Surface attributes and image format queries still
advertise P012. Firefox 162 on GB205 kept VP9 Profile 2 12-bit and HEVC Main12
on the VA-API decoder with this descriptor instead of falling back to software.

Client DMA-BUF import is implemented for `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`
and `DRM_PRIME_3` descriptors with composed or separate layers and one or two
objects. Each referenced object is converted from its NVIDIA render-node GEM
handle through NVKMS to an RM object, mapped into the decoder's GPU address
space and retained until the storage is released. The driver duplicates the
client fd, validates format, dimensions, pitches, object bounds, non-overlap
and the complete uncompressed block-linear modifier against the decode GPU's
page kind, generation and sector layout. Block-linear geometry is derived
from the modifier's GOB height (2–16 GOBs); two-GOB local VRAM is shared
directly with NVDEC, while higher-GOB or linear NV12 destinations use the
copy path and other formats remain direct-only where supported. Legacy
`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME` is rejected because its missing
modifier does not establish a safe layout. The `regression-import` suite uses a
test interposer to import GBM 16-GOB allocations and exported NV12/P010/P012
surfaces through FFmpeg; all checked fixtures matched software after
`hwdownload` on the RTX 5070.

Set `NVD_SPLIT_PLANES=1` before opening the VA display if a Vulkan client
shows corrupted colours with a single DMA-BUF. On same-GPU tiled NV12 paths
with virtual range support, the driver maps two VRAM allocations into one
contiguous decoder address range. Both composed and separate-layer exports
then use two DMA-BUF objects with zero plane offsets. Decode and references
still share the same storage with presentation. There is no extra copy.
The trade-off is a second object and up to 64 KiB of extra alignment padding
per surface. Clients that require a single object should leave this unset.
Linear exports are unchanged. See the [Vulkan investigation](va-vulkan-import.md).

The following sketch extends this to more objects and deferred presentation.

```c
struct nv_surface_storage {
    nv_layout layout;          /* per-object modifiers, plane offsets and pitches */
    rm_region objects[4];
    rm_gpu_mapping gpu[4];
    enum nv_storage_kind kind; /* includes private layouts such as Kepler tile16x16 */
    bool imported, exportable;
    unsigned refs;
};

enum nv_content { NV_EMPTY, NV_PENDING, NV_READY, NV_FAILED };

struct nv_surface {
    /* existing device, geometry, usage, lock and lifetime fields */
    nv_surface_storage *decode;
    nv_surface_storage *display;
    nv_surface_storage *presentation;
    nv_decoder *decoder;      /* weak last writer */
    const nv_decoder_ops *producer_ops; /* static, valid after context teardown */
    nv_present_info present_info;       /* owned snapshot for this generation */
    uint64_t generation, presentation_generation;
    enum nv_content content;
    int result;
};
```

Each populated role holds a reference. The visible role and presentation may point to the same storage.
Release mappings and object references only on the final drop. Track layout
on each storage independently. A DRM modifier of zero explicitly means linear.
Private decoder layouts need their own identifier. Never describe them as
linear for convenience.

### Choosing storage

| First operation | Initial choice | Subsequent use |
|---|---|---|
| Import | Retain the supplied objects as presentation storage with their exact plane layout | Validate them for direct decode when the decoder is known |
| Export | Allocate a default presentation layout from the device, format, client modifier list and presentation hint | Prefer a native exportable layout where known, otherwise a verified conversion destination |
| Decode | Ask the decoder for its preferred reconstruction layout, favouring an exportable one compatible with the surface constraints | On first export reuse that allocation if possible, otherwise materialise the current image in separate presentation storage |

A successful import or export fixes presentation identity and geometry for
the surface lifetime. Repeated exports return fresh caller-owned fds for the
same objects. Compose layers or separate them using the same plane table.
Close temporary RM fds and GEM handles on all paths. Track overlapping
imports by backing object or reject them. See [client imports](nvdec-client-import.md).

When a decoder first writes a surface, or the writer changes:

1. Check whether the presentation storage can serve as reconstruction.
   Validate write **and reference read** support, object addressing, GPU
   mappings, memory kind, pitches, padding, field and plane offsets,
   alignment, modifier and any codec-specific reconstruction requirements.
   A compatible allocation is promoted by taking a second reference to it.
   No bytes move and no exported descriptor changes.
2. Otherwise reuse compatible private decode storage or allocate it lazily.
   Keep old storage pinned until its last use. A decoder may replace its
   private reconstruction on a fresh write, never a published presentation
   allocation. Reject an unsupported required conversion before submitting.
3. Keep prediction on the reconstruction. Where storage differs, run the
   GPU conversion after each write to a published image, even if the client
   never exports again. On late export of a completed private decode, perform
   the initial conversion before returning success in the synchronous path.
   Record the presentation generation only after successful conversion.
   Empty surfaces need no initial copy. A failed conversion must never
   expose stale pixels as a successful result.

Serialise first export with allocation and submission. The client synchronises
before reading and finishes external access before reuse. AV1 film grain can
require separate output even with identical layouts. Preserve grain-free
reconstruction for references.

### Hardware limits

Modern [MPEG-2](../src/va/nvdec/mpeg2_nvdec.c) binds the reconstruction base
and describes pitches and field offsets in the descriptor. Derive these from
the selected storage, checking 256-byte offset units and address range.
[Kepler MPEG-2](../src/va/nvdec/mpeg2_mspdec.c) uses split MSVLD/MSPDEC
and private tiled field storage. Keep it for prediction.

On the GTX 760, the MSPPP `0x1400` output writes progressive woven NV12 in
Kepler's 64×16 block-linear layout, matching EGL modifier
`0x03000000004fe011`. The `0x1000` output weaves fields at a 640-byte linear
pitch; `0x1010` keeps fields separate. The driver uses `0x1400` for same-GPU
NVIDIA block-linear presentation and `0x1000` for linear destinations. See
[MSPPP experiments](msppp.md#egl--dma-buf-interoperability). Changing the
allocation format alone did not change the bytes.

The [VA MPEG-2 implementation](../src/va/nvdec/mpeg2_mspdec.c) uses three
channels and submits asynchronously. Each channel releases a separate
semaphore slot with the same picture sequence number. MSPDEC waits for MSVLD
and MSPPP waits for MSPDEC on the GPU through host-semaphore acquires.
Submission queues all three stages and returns; retirement waits for MSPPP on
`vaSyncSurface` or a status query. The job's decode fence tracks MSPDEC
reconstruction while its completion fence tracks MSPPP presentation. Each
picture owns its input workspace until retirement. Channel allocation enables
the PBDMA acquire timeout and host acquires enable switch-on-failure, so a
failed stage raises a robust-channel error instead of blocking FIFO scheduling
forever. Profile queries and context validation use the RM MPEG-2 capabilities
(4032×4048 on VP5). The MSPDEC workspace reserves three 256-byte units
per macroblock column across the full stride range.

The intermediate ring must accommodate the output of MSVLD before
MSPDEC starts reading. On GK104 the original 0xe1200-byte ring timed
out at 3840×2160. An 8 MiB ring fixed that fixture. The implementation
budgets 256 bytes per coded macroblock, rounds up to a power of two
with a minimum of 1 MiB and reuses the largest allocation in the context.
This empirical rule has no verified worst-case bound for high-detail streams.

The first target can be allocated before the decoder workspace. The former
order dependency was an [MSVLD bitstream addressing error](rm-portability.md#kepler-stream-segments).
An adjacent surface mapping could mask the out-of-bounds read.

The surface owns two allocations. The client modifier constrains presentation
only. The private decode allocation in VRAM has no DRM layout and stores
two fields per plane in 16×16 byte tiles. References always use that storage.
The first decode or export allocates block-linear presentation storage for
NVIDIA display (local VRAM on the same GPU, RM system memory on another
NVIDIA GPU except on R470), or pitch-linear presentation storage otherwise.
This prototype runs MSPPP on every picture, even before first export.
An export after decode therefore needs no additional submission. Writable
exports are unsupported because updates would bypass the reconstruction.

For GP106, the [Pascal copy engine](../src/va/nvdec/copy.c)
detiles the private block-linear reconstruction into system memory for another NVIDIA display or pitch-linear storage for a
foreign display, when RM reports both `PASCAL_DMA_COPY_B` and `COPY0`.
Blackwell selects `BLACKWELL_DMA_COPY_B` in the same way when `CAB5` and
`COPY0` are present; static assertions check that the needed CAB5 methods
and fields match C1B5, so both use one transfer encoder.
Kepler selects `KEPLER_DMA_COPY_A` when `A0B5` is advertised. GK104 reports
its two copy engines as `COPY1` and `COPY2` rather than `COPY0`, so profile
selection records an advertised copy engine and the copy channel uses it.
The R470 CUVID trace allocates `A0B5` with no allocation parameters. Static
assertions check that the used A0B5 methods and fields match C1B5. The copy
context and generic per-plane encoder were exercised on the GTX 760 with R470
including a padded linear → block-linear → cropped linear round trip; no
Kepler decoder path uses the copy engine yet.
The same copy path also writes pitch-linear local VRAM for a same-GPU
linear-only request or imported linear presentation surface. Native
same-GPU presentation continues to export the block-linear reconstruction
directly. The `rm-copy-local` tool verified block-linear local VRAM to
pitch-linear system and local VRAM copies with CAB5 on the RTX 5070.
Blackwell cross-GPU presentation still needs a hardware test with a second
GPU or display.

For cross-GPU presentation, NVDEC writes a private two-GOB NV12 allocation
in VRAM. For another NVIDIA GPU, the copy channel or MSPPP writes into
RM system memory. R470 requires pitch-linear output even if the client
requests a tiled modifier. A tiled-only list fails negotiation. Other
branches still default to the consumer's block-linear modifier and need
independent cross-card texture sampling checks.
The copy channel acquires the decode semaphore before launching one
non-pipelined transfer per plane and the final plane releases a second
semaphore. `vaEndPicture` waits only for that final release. Every new write
refreshes presentation, including when a client keeps an earlier export
open. On dedicated GPUs, the system allocation uses ordinary system-memory flags
because RM rejects `NVOS32_FORMAT_BLOCK_LINEAR` on system memory; the layout is
carried by the copy/MSPPP destination setup and the exported modifier.

On zero-FB/unified systems there is no separate VRAM class. A semantic
`RM_MEMORY_KIND_LOCAL` placement is backed by `NV01_MEMORY_SYSTEM` with
contiguous block-linear image attributes (or 4 KiB system attributes for
linear images, scratch and USERD), while preserving the existing
direct-decode and presentation policy. Such surfaces map with cache snooping, and block-linear
NVKMS exports set `genericMemory`. A block-linear DMA-BUF imported as system
memory on a unified device is treated as local placement. These changes are
covered by mock RM tests only; pixel, mapping, modifier and presentation
verification on zero-FB hardware remains outstanding.

| Destination | Presentation allocation | Export path | Separate layers |
|---|---|---|---|
| Same NVIDIA GPU, native | Block-linear local VRAM | RM object fd → NVKMS GEM → PRIME | R8, RG88 |
| Other NVIDIA GPU, default outside R470 | Block-linear RM system memory | RM object fd → NVKMS GEM → PRIME | R8, RG88 |
| Other NVIDIA GPU, R470 or linear-only | Linear RM system memory | RM object fd → NVKMS GEM → PRIME | R8, RG88 |
| Foreign (Intel) | Linear shared system pages | NVIDIA DRM userspace GEM → PRIME → i915 | R8, GR88 |

Linear exports use one DMA-BUF with modifier zero; block-linear exports use
the shared NVIDIA modifier.

**Between NVIDIA GPUs**, the block-linear path writes the same layout into
system memory for producer and consumer. Local VRAM export through NVKMS
imported on the other card returned incorrect pixels on 470.256.02, and
the userspace GEM path failed with `EGL_BAD_ALLOC`; both remain unsuitable
for this pair. In historical framebuffer readback tests, both block-linear directions between the GTX 1060 and GTX 760
matched all six 640×360 MPEG-2 I/P and I/P/B fixtures on R470.256.02
(36 frames each), using C1B5 for NVDEC and MSPPP for Kepler. Peer-to-peer
VRAM access remains unverified. [Texture sampling on R470](va-playback.md#cross-card-texture-sampling-on-r470)
exposed a TEX LAYOUT fault that framebuffer readback missed.

**For Intel**, the NVKMS route for
RM-allocated system memory failed when i915 requested the scatterlist.
[RM memory](../src/va/rm/memory.c) now allocates anonymous shared pages
and registers their virtual address with `rm_object_alloc` using
`NV01_MEMORY_SYSTEM_OS_DESCRIPTOR`. The [RM transport](../src/va/rm/transport.c)
handles that class through `rm_abi_ops.alloc`. The Unix
`NVOS32_FUNCTION_ALLOC_OS_DESCRIPTOR` operation pins the pages and returns
an RM-generated handle. A direct `NV_ESC_RM_ALLOC` of the virtual address
returned `NV_ERR_NOT_SUPPORTED` on R470. The coherent GPU mapping lets MSPPP or the Pascal
copy engine write those pages directly. [NVIDIA DRM](../src/va/drm/dmabuf.c) pins
the same pages through `DRM_IOCTL_NVIDIA_GEM_IMPORT_USERSPACE_MEMORY`.
The GEM handle produces the DMA-BUF. No memfd or CPU pixel transfer is
needed. The mapping stays alive until the RM memory object is released.

Each exported storage object retains its PRIME fd until destruction.
[Export](../src/va/va/export.c) duplicates it with `F_DUPFD_CLOEXEC`
for each caller. Re-registering the same pages on every export would
create different DMA-BUF identities. The client must synchronise before
reading and finish reading before reusing the surface. Arbitrary imported
arbitrary pitches remain unverified; tiled MSPPP destinations are verified
for same-GPU NVIDIA display. See [open questions](msppp.md#open-items) and
[small surfaces](nvdec-small-surfaces.md).

### Decoder-owned auxiliary storage

Use the same private allocation path for imported and internal images.
Each decoder owns its auxiliary allocations and mappings. Key reference
state by surface identity and content generation. A decoder can use
individual allocations or suballocate an indexed array. Pin retained
entries and their surface identities while needed. Evict obsolete entries
after the last dependent use and release all remaining entries on teardown.
No surface owns auxiliary memory or exports it. A weak last-writer link
alone does not prove the decoder still has valid reference state.

#### Examples by codec

| State | Proposed home | Constraint |
|---|---|---|
| AV1 saved CDF, temporal motion vectors and segmentation map | Three aligned ranges in a decoder entry for the reconstruction | [Current AV1 layout](../src/va/nvdec/av1_nvdec.c) uses 12 KiB plus NVIDIA's two [size macros](../open-gpu-doc/classes/video/nvdec_drv.h#L1678). At 3840×2160 this is 780 KiB |
| [H.264 motion vectors](h264-nvdec.md#reference-lifetime-and-temporal-direct-prediction) | One contiguous decoder-owned array indexed by picture slot | Preserve DPB positions separately from picture slots. Backend state tracks writer sequences without retaining surface pointers |
| HEVC colocated motion vectors | Per-reference decoder storage if individually addressable | Investigate base-plus-index addressing. Reserve a contiguous context array if required |
| VP9 previous motion vectors, segmentation and probability state | Context while the current ping-pong scheme suffices | Move only state that follows a retained picture into per-reference storage |
| MPEG-1/2, MPEG-4, VC-1 and VP8 | Context scratch by default | Establish which data must survive to reference a specific picture before allocating per-reference state |
| AV1 film grain output | Separate display image when grain is requested | Keep the reconstruction grain-free for prediction. A full image is outside the aux budget |

Each codec supplies sizing and binding functions. Size only the active
codec’s state, including required alignment and padding. Scratch offsets
from fixed-size captures are not general sizing formulas.

Grow the input and auxiliary workspaces by allocating and mapping the
replacement before releasing the old mapping. A failed allocation or map
must leave the previous history and mappings intact. Reject auxiliary
growth while a picture references prior state or is the second field of a
field pair, because reallocating discards that history. A fresh sequence or
key picture without references may establish a larger layout.

AV1 can inherit a segmentation map or saved CDF from an older reconstruction.
If B inherits A's map and C later references B, reusing A must not corrupt
B. Prefer materialising the inherited state in B's block before signalling
completion. Verify firmware behaviour first. Otherwise copy only the
inherited ranges on the GPU or retain independent storage until the last
dependent reference retires. A fence for an already completed read cannot
protect data needed by a future submission.

## Decoder architecture

Decoding is split into a VA codec adapter and a hardware decoder:

```text
VA buffers → va/decode/<codec> → nv_picture → nvdec/<codec>_<identifier> → rm/channel
```

- The VA adapter resolves IDs, accumulates slices and fills codec parameters.
- The hardware implementation chooses compatible storage, completes the
  descriptor and emits class-specific packets. It contains no libva types.
- The VA context owns picture assembly. The decoder core manages submission
  resources, pins, completion and errors.

The current tree keeps VA-API files under `src/va/va/` and kernel-facing code
under `src/va/rm/` and `src/va/drm/`; the hardware decoder layer lives in
`src/va/nvdec/` alongside `rm/` and `drm/`, not inside `va/va/`. The former
compatibility tester has been removed; the resulting layout is `src/va/` with
`rm/`, `drm/`, `nvdec/`, `video/` and `va/` subdirectories.

```text
src/va/va/context.{h,c}            VA context pool and lifecycle
src/va/va/buffer.{h,c}             VA buffer pool and map/unmap
src/va/va/decode/<codec>.{h,c}     VA parameters -> nv_picture
src/va/video/decoder.{h,c}         nv_decoder, ops registry, selection
src/va/video/{picture,<codec>}.h   nv_picture, codec wrappers and bitstream
src/va/va/submit.c                surface binding and synchronous dispatch
src/va/nvdec/<codec>_<identifier>.{c,h}  hardware decoder implementation
```

Use the engine family or class protocol as the identifier. For example,
`mpeg2_nvdec.c` and `mpeg2_nvdec.h` cover the single-engine classes that
share a submission protocol. `mpeg2_mspdec.c` and its matching header
cover MSVLD parsing, MSPDEC reconstruction and MSPPP presentation.
[Generic decoder code](../src/va/video/decoder.c) owns selection and lifetime.
[NVDEC](../src/va/nvdec/nvdec.c) and [MSPDEC](../src/va/nvdec/mspdec.c)
own channel setup and submission for their respective protocols.

For the split engines, `mspdec_begin` prepares three command buffers with
the common setup and cross-channel host-semaphore waits. Each codec appends
its MSVLD parser methods, binds its MSPDEC picture slots and adds any MSPPP
processing such as VC-1 range mapping. `mspdec_submit` checks all three
buffers, advances the sequence, dispatches all stages and waits once for
MSPPP. Adding a codec with the same protocol requires no dispatch branch in
`mspdec.c`.

The copy path uses the RM class identifier A0B5 on Kepler, C1B5 on Pascal
and CAB5 on Blackwell. Keep class differences handled by `rm_profile` in the
same implementation. Both paths share the hardware-independent VA adapter
`va/decode/mpeg2.c`.

Layouts carry an explicit `image_kind` and `gob_height` (the modifier's log2
GOBs per block), so block-linear settings survive modifier invalidation on
private images. A device-owned `nv_copy_context` owns the copy channel and
accepts region lists plus optional wait and caller-supplied completion fences
(the decoder uses slots on its own completion semaphore). It derives
per-plane pitches, offsets, source origins, block setup and CAB5 `KIND_BPP`
from the two layouts and emits one transfer per plane, acquiring the wait
fence before the first launch and releasing completion only on the final
plane. The decoder records that completion as its job fence; surfaces retain
the latest write fence. `vaSyncSurface` waits on that surface fence, and
`vaGetImage` acquires the same source fence and waits on its own destination
copy or CPU-copy completion. A linear-to-block-to-linear cropped round
trip with padded rows and chained completion fences was verified on the RTX
5070, GTX 1060 with C1B5 and GTX 760 with A0B5. The GTX 1060 cross-GPU
MPEG-2 check also verified NVDEC block-linear → linear detiling through C1B5
for all six I/P and I/P/B fixtures with byte-exact EGL comparison.

### Decoder object and operations

The synchronous implementation uses [nv_decoder_ops](../src/va/video/decoder.h).
[Profile resolution](../src/va/va/config.c) pairs each implemented adapter
with a backend and retains the hardware capabilities unchanged. [VA
submission](../src/va/va/submit.c) locks the pinned surfaces, checks the
writer and coded extent, and calls [video submission](../src/va/video/submit.c).
The backend's allocation-free `plan` callback takes the presentation spec
of each client target. It returns reconstruction and optional display
specifications, plus the output operation for each client target.

| Backend | Destination | Reconstruction and output |
|---|---|---|
| NVDEC | Two-GOB block-linear local NV12 | Reuse that allocation directly |
| NVDEC with C1B5/CAB5 | Linear NV12 or imported higher-GOB block-linear NV12 in local/system/shared memory | Private two-GOB block-linear NV12, followed by a detiling or block-layout copy |
| MSPDEC with MSPPP | Two-GOB block-linear NV12 on same-GPU NVIDIA, otherwise linear NV12 | Private 16×16 split fields sized by coded height, followed by a weave into the destination |

The backend checks prediction layouts via `reference_compatible` before
any allocation or channel startup. Video submission then acquires storage
and binds the reconstruction, ordered references, optional display and
client presentations. All bindings borrow their layouts until
the synchronous submission completes.

The following longer-term sketch includes a standalone presentation
callback and a reusable job. The current implementation always plans with
a destination, including when decode precedes the first export.

```c
typedef struct nv_decoder_config {
    rm_device *dev;
    const rm_profile *profile;
    const nv_decode_caps *caps;
    enum nv_decode_codec codec;
    uint32_t width, height;
    uint32_t fourcc;
    uint8_t bit_depth;
    uint32_t chroma;
} nv_decoder_config;

typedef struct nv_decoder_ops {
    const char *name;
    enum nv_decode_codec codec;

    /* Select this implementation from the card profile. */
    bool (*matches)(const nv_decoder_config *cfg);

    int (*plan)(const nv_decoder *dec, const nv_picture *pic,
                const nv_surface_alloc *presentation,
                const nv_surface_alloc *display_presentation, nv_decode_plan *out);
    bool (*reference_compatible)(const nv_surface_alloc *target, const nv_surface_alloc *ref);
    int (*create)(nv_decoder *dec);
    void (*destroy)(nv_decoder *dec);
    int (*decode)(nv_decoder *dec, nv_job *job, const nv_picture *pic);
    /* Standalone conversion only for first export after decode. */
    int (*present)(rm_device *dev, const nv_present_info *info,
                   const nv_surface_storage *src, nv_surface_storage *dst);
} nv_decoder_ops;

typedef struct nv_va_codec_ops {
    size_t picture_size;
    int (*begin)(nv_va_context *ctx, nv_picture *pic);
    int (*process_buffer)(nv_va_context *ctx, nv_picture *pic,
                          const nv_va_buffer *buffer);
    int (*finish)(nv_va_context *ctx, nv_picture *pic);
} nv_va_codec_ops;
```

Keep `matches` in the static registry if shared by several codecs.
Store the validated config in the decoder before calling `create`.
Only the VA adapter needs incremental callbacks. The hardware decoder
receives one complete picture. Use shared family layout helpers during
preparation to choose or validate storage before writing the job.
The decoder core owns channel lifetime, semaphore and reusable job. Codec
state, including detached auxiliary allocations, lives in `dec->state`.

### Presentation after decode

**Destination known at submission.** For imported or previously exported
storage, bind the presentation destination to the job before calling
`decode`. If it differs from reconstruction, the decoder appends the
conversion commands to the decode work. Never call `present` here. Use
in-order execution where supported. For a separate copy or MSPPP channel,
queue a GPU-side wait on the reconstruction release before the conversion.
Verify that dependency mechanism on each supported engine pair. Queue both
stages before the host waits. Signal job completion after the final write
and retain both allocations through completion. Direct sharing needs no
conversion commands.

**First export after decode.** Only `vaExportSurfaceHandle` can request
a standalone conversion via `producer_ops->present`. Under the surface
lock, skip empty images, propagate failed writes and skip generations
already presented. If the two roles share storage, mark the generation
presented immediately. Otherwise pin both allocations and call `present`.
If the callback is absent, reject the standalone conversion. Wait for
completion before returning fds. On failure, retain the reconstruction
for retry and leave the presentation generation unchanged.

Both paths advance `presentation_generation` only once the destination
contains the completed image. Repeated exports require no further GPU work.

On successful decode, save the static ops pointer and a small, self-contained
`nv_present_info` alongside the reconstruction generation. Include any
required visible geometry, field arrangement and conversion parameters
that cannot be derived from the storage layouts. Replace them on the next
write. Never borrow the picture, job or decoder's auxiliary memory.
The callback can use a lazily created, device-owned copy or MSPPP channel
with serialised access. This lets a client destroy the context **before**
first export without forcing a copy on every context teardown. If a codec
needs transient state for synthesis, produce that output while the state
is live or retain the required inputs independently.

### Future option: additional presentation formats via the copy engine

Stock FFmpeg 8.1.4 recognises `422H`, `Y210` and `Y212` for HEVC 4:2:2
but lacks VA mappings for the native `P208`, `P210` and `P212` surfaces.
Prefer native presentation when possible and keep native reconstruction
for references. When a client requests another layout, the planner could
queue a lossless copy into separate presentation storage.

Start with `P208` to `422H`. Generalise the existing planar 4:4:4 copy
to split interleaved UV at half the luma width. For packed `Y210` and
`Y212`, first test whether two copy passes can write alternating luma
and chroma components while `NO_WRITE` preserves the other components.
Verify exact results on linear and block-linear destinations before
advertising each conversion. Check playback and DRM PRIME export with
unpatched FFmpeg and no test aliases.

If masked writes work, consider `YUY2`, `UYVY`, `XYUV` and `Y412` as
client needs arise. `Y410` requires bit packing beyond simple component
remapping.

### Selection and class parameterisation

Implementations are not keyed on a raw class ID or one enum per GPU generation.
The protocol differences are:

- **Modern NVDEC family**: Pascal, Ampere, Hopper and Blackwell share the
  single-engine protocol. NVDEC selects immutable submission features at
  channel open. Codec backends use these features for descriptor layouts,
  scratch buffers and address methods. These choices can vary independently
  as more traces become available.
- **MSPDEC family**: GK104 uses MSVLD and MSPDEC on two channels for
  decode and a third MSPPP channel for presentation. For [VC-1 range
  mapping](vc1-nvdec.md#va-api-on-gtx-760), MSPPP applies the display
  transform while weaving the fields directly into presentation storage.

Selection is a list of `(codec, matches, ops)` entries, specific before
generic. A modern entry's `matches` checks the single-engine path; a Kepler
entry checks `profile->reconstruction_class != 0` and the decoder class. A
future class with a different protocol adds another match entry. Tests can
fabricate `rm_profile` and `nv_decode_caps` to cover every selection and
`nv_decoder_config` combination without a GPU.

`vaCreateConfig` rejects profiles whose codec has no decoder implementation,
and `vaQueryConfigProfiles` filters through the same availability check so the
driver does not advertise profiles it cannot create.

### Picture representation and VA adapters

```c
typedef struct nv_dimensions { uint32_t width, height; } nv_dimensions;
typedef struct nv_reference {
    nv_surface *surface;
    uint64_t generation;
} nv_reference;
typedef struct nv_bitstream {
    uint8_t *data;
    size_t size, capacity;
    uint32_t *offsets;
    size_t count, offset_capacity;
    bool fragment_open;
} nv_bitstream;

typedef struct nv_picture {
    nv_surface *target, *display_target;
    uint64_t target_generation;
    nv_reference *references;  /* unique pins and captured generations */
    size_t reference_count, reference_capacity;
    nv_dimensions coded, reconstructed, display;
    nv_bitstream bitstream;    /* owned bytes and logical slice offsets */
} nv_picture;

typedef struct nv_picture_mpeg2 {
    nv_picture base;
    nvdec_mpeg2_pic_s setup;
    nv_surface *forward, *backward; /* borrowed from the pinned set */
    /* add split-engine inputs only where setup cannot represent them */
} nv_picture_mpeg2;
```

Allocate and zero the concrete wrapper using `picture_size`. Embed the
[NVIDIA descriptor](../open-gpu-doc/classes/video/nvdec_drv.h) for codecs
where available. The VA adapter writes the shared codec fields directly,
including MPEG-2 picture flags, f-codes and quantisation matrices in the
required order. Keep persistent defaults and matrix updates in codec state.
The modern builder copies the descriptor into mapped job memory and patches
layout, lengths and hardware-specific fields there. Never copy the enclosing
wrapper or CPU pointers to firmware. Kepler translates the same fields into
its split headers, using additional wrapper fields only when necessary.

The client chooses references and display order. Separate semantic roles
from lifetime tracking. For modern MPEG-2, bind both luma and chroma methods
at each index to the corresponding base, using the descriptor for plane
offsets. Follow the [tested bindings](../src/va/nvdec/mpeg2_nvdec.c).

| Picture | Index 0 | Index 1 | Index 2 |
|---|---|---|---|
| I | Target | Target | Target |
| P | Target | Forward | Forward |
| B | Target | Forward | Backward |

Reject missing required references. Unused bindings introduce no extra
read dependencies. The command's picture index is separate from these
offset indices. Only codecs needing persistent hardware slots manage them.

### First implementation

1. Wire context and buffer lifetime into the existing config and surface pools.
2. Assemble progressive MPEG-2 pictures from VA buffers. Verify I, P and B
   bindings and slice tables against the historical compatibility decoder.
3. Use one synchronous job on Blackwell. Verify an I-frame, then moving
   fixtures in client display order through native EGL. Exercise export
   before decode, after decode and once across repeated writes.
4. Verify Kepler reconstruction and MSPPP presentation on NVIDIA and Intel.
5. Extend to additional codecs and asynchronous submission after validating
   ownership, error handling and reuse.

## Decoder, buffers and outstanding work

```c
struct nv_va_buffer {
    struct nv_object base;
    VABufferType type;
    size_t element_size, count, capacity;
    void *data;
    unsigned maps;
};

struct nv_image {
    struct nv_object base;
    VAImage description;
    struct nv_va_buffer *buffer;
};

struct nv_job {
    rm_memory *memory;
    rm_cpu_mapping cpu;
    rm_gpu_mapping gpu;
    rm_region input, setup, status;
    uint32_t completion_value;
};

struct nv_decoder {
    const nv_decoder_ops *ops;
    nv_decoder_config config;
    void *state;
    nv_channel *channel, *vp_channel; /* second channel for split decode */
    rm_semaphore *done;
    nv_job job;
};

struct nv_va_context {
    struct nv_object base;
    pthread_mutex_t lock;
    VAProfile profile;
    uint32_t width, height, rt_format;
    struct nv_decoder *decoder;
    struct nv_picture *building;
};
```

| Type | Created and owned by | End of lifetime |
|---|---|---|
| `nv_decoder_ops` | Static hardware decoder table per `(codec, family)`, selected from `rm_profile` and `nv_decode_caps` as described in [Decoder architecture](#decoder-architecture) | Library unload |
| `nv_va_context` | Driver copies validated config values, pins the selected `nv_decoder` and tracks the picture being built | Context teardown below |
| `nv_decoder` | Decoder core creates channels, scratch, completion semaphore, a reusable job and codec state in `nv_decoder.state` | Drain jobs, clear surface links and aux, free channels, semaphore, scratch and codec state |
| Codec state and `nv_reference` | Codec init creates typed private state behind `state`. Decoder maintains reference slots, picture order, field state and stream history as needed | Release slot pins on eviction or reset. Codec destroy frees remaining state after drain |
| `nv_va_buffer` | API buffer constructor allocates CPU data. Map/unmap borrows the data while mapped | Free after removal and final use. `vaRenderPicture` copies required contents so the client can reuse or destroy its buffer |
| `nv_image` | Image constructor owns a buffer ID. | Destroy the buffer with its image |
| `nv_picture` | Context begins one picture, pins targets and references and accumulates parameters and slice bytes | Release after synchronous completion or abort |
| `nv_job` | Decoder allocates one reusable mapped work area. The context keeps the picture and pins alive through completion | Reuse after retirement. Free on decoder teardown after quiescence |

Codec-specific state can use separate `nv_h264_state`, `nv_hevc_state`,
`nv_av1_state` and equivalent structures in each codec module. Their exact
firmware fields follow the [coverage matrix](nvdec-codec-coverage.md).
The public VA buffers are distinct from RM allocations (`rm_memory`) and
surface storage. CPU image readback may need staging. Native DMA-BUF export
does not go through the CPU image path.

The sketches above combine layers for readability. Keep the VA adapters,
`nv_va_context` and lifetime pins in `va/`, the hardware decoder ops and
builders in `nvdec/`, and command packing and submission in `rm/channel`.
Keep borrowed surface regions pinned through completion.
It never uses the surface's decoder back-pointer. The picture owns its embedded
codec parameters. Free it on abort or job retirement. Track
coded, reconstructed and visible dimensions per picture independently of
context limits and allocated plane geometry. The MPEG-2 adapter takes the
coded size from the picture parameters. At submission, `nv_decoder.coded`
drives the macroblock counts. A failed submission restores the previous
size. The storage layout supplies pitch and field offsets, even when the
coded picture is smaller. A display crop does not change either value.
AV1 size overrides and
super-resolution can change these without changing pitch or allocation.

### Bitstream assembly

Each picture owns an `nv_bitstream`. The VA adapter copies slice parameters
until their data arrives, including across multiple `vaRenderPicture` calls.
The builder reserves space, appends bytes, records offsets and inserts
codec-required start codes once per logical slice. Handle arrays of slices
and the VA begin, middle, end and complete slice flags. Reject invalid
fragment order, unfinished slices at end, out-of-range source spans and
overflow before growing storage or narrowing offsets to firmware fields.

Reset the builder on abort or after the job completes. Reuse its
capacity with a bound on retained memory. A later optimisation can write
directly into mapped job input memory. In that case the job owns the
allocation and the builder borrows the byte span. Never retain a pointer
into a client's VA buffer after processing the call.

### Image API priorities

Prioritise DMA-BUF export and `vaGetImage` for explicit CPU downloads such
as FFmpeg's `hwdownload`. Investigate copy-engine detiling into reusable
linear staging storage. Keep `vaDeriveImage` unsupported initially. Some
clients have preferred it over DMA-BUF when available. Recheck client
behaviour and measure copies before enabling it. Defer `vaPutImage` until
a concrete upload use case warrants it.

FFmpeg 8.1.4 explains the observed image calls (`libavutil/hwcontext_vaapi.c`):

- `vaapi_frames_init` probes `vaDeriveImage` once per `AVHWFramesContext`
  using a temporary surface and destroys the image on success. A failure
  disables direct mapping for that pool. It is not a per-frame decode call;
  repeated warnings come from creating multiple frames contexts or processes.
- `vaapi_map_frame` uses `vaCreateImage` and `vaGetImage` for a CPU-visible
  software frame such as `hwdownload`. With a read request it takes this
  path even when `derive_works` is set, unless direct mapping was requested.
- `vaapi_map_to_drm` tries `vaapi_map_to_drm_esh` (`vaExportSurfaceHandle`
  with DRM PRIME 2) first. It falls back to `vaDeriveImage` plus
  `vaAcquireBufferHandle` only when the export call returns
  `VA_STATUS_ERROR_UNIMPLEMENTED`.

Implementing `vaDeriveImage` therefore does not replace the DMA-BUF export
path while `vaExportSurfaceHandle` succeeds. It does change direct CPU map
and write paths, and makes the fallback succeed whenever export reports
`VA_STATUS_ERROR_UNIMPLEMENTED`. Verified against the local FFmpeg 8.1.4 on
the RTX 5070: a DRM PRIME `hwmap` caused one failed derive probe and no
image creation, while `hwdownload` added a failed `vaCreateImage` after the
probe.

mpv 0.41.0 exposes a related per-frame path. Its autoconvert target list
stores VAAPI with an unset sub-format, so it cannot directly match a
`vaapi[nv12]` frame. It probes same-hardware conversion with a temporary
16x16 software-to-VAAPI upload (`f_hwtransfer.c` `try_format_upload` and
`hwdec_vaapi.c`), which reaches `vaapi_transfer_data_to` with
`MAP_WRITE | MAP_OVERWRITE`. While the derive probe fails, FFmpeg tries
`vaCreateImage` here, followed by `vaMapBuffer` and `vaPutImage` on unmap.
Failure makes mpv insert its `hwdownload` fallback. Each frame then calls
`vaCreateImage` and `vaGetImage`; when those fail, mpv's hwdownload filter
passes the original VAAPI frame through to the VO, so display still uses
DMA-BUF export but the log reports an error for every frame. Verified with
the local mpv against the RTX 5070.

Working `vaCreateImage` and image-buffer mapping are enough to change this.
In `vaapi_map_frame`, `vaPutImage` runs later from `vaapi_unmap_frame`,
whose status is only logged; `vaapi_transfer_data_to` still returns success.
mpv's same-hardware probe therefore passes without checking the surface
contents, and its autoconvert keeps the VAAPI pass-through path instead of
inserting `hwdownload`. Actual display frames still go through
`vaExportSurfaceHandle`. `vaDeriveImage` is still not needed on this path.

The existing nvidia-vaapi-driver illustrates this: its `vaDeriveImage`
returns `VA_STATUS_ERROR_OPERATION_FAILED`, `vaCreateImage` and
`vaGetImage` use a host-mapped image buffer and CUDA copy, and `vaPutImage`
returns success without writing anything. mpv's probe succeeds and frames
stay on VAAPI/DMA-BUF. Its no-op `vaPutImage` would make a real upload
silently leave the surface unchanged; do not imitate that success return.
An unimplemented put still lets the probe pass, but logs one error and also
leaves real uploads unsupported. `vaDeriveImage` failure status only needs
to be non-success; any such result disables direct mapping.

The older driver's `vaGetImage` is not directly portable: it copies from
CUDA arrays with `cuMemcpy2D` and assumes matching image/surface formats.
Its NV12-to-ARGB conversion belongs to the VideoProc path, not the image
API. The implemented image path is plane-preserving and matching-format
only: NV12, P010, P012, NV16/P208, P210, P212, 444P/Q416 and
NV24/P410/P412 are exposed when supported by the device; a format mismatch
returns `VA_STATUS_ERROR_INVALID_IMAGE_FORMAT`.

A `VAImage` is a tightly packed pitch-linear `RM_MEMORY_KIND_SYSTEM`
buffer with a CPU mapping, described by its `VAImage` pitches, offsets and
`data_size`. `vaCreateImage` creates the backing and a `VAImageBufferType`
buffer sharing that storage. `vaGetImage` waits on the surface's
`last_write` fence and chooses:

- CPU row copies when presentation is linear system/shared memory,
- the device copy context when presentation is block-linear or local VRAM,
  acquiring the source fence and waiting on the copy completion fence.

The destination is always anchored at the image origin and uses the copy
context's rectangle support for crops; no staging allocation or per-codec
MSPPP recipe is required. `vaDestroyImage`, `vaMapBuffer`/`vaUnmapBuffer`
and image buffer info are wired to the image backing. `vaPutImage`,
`vaDeriveImage` and subpictures remain unsupported. The `regression-image` suite
covers FFmpeg `hwdownload` against software references for NV12, P010 and
P012, including split-plane NV12, and matched on the RTX 5070.

### Capability, status and error contracts

The [selected decoder class and RM capability bytes](nvdec-capabilities.md#driver-policy)
determine coded dimensions and the maximum number of 16×16 blocks per picture.
Both context creation and submission enforce these limits. Surface dimensions
are checked independently so a padded target does not consume extra blocks.

`vaQuerySurfaceAttributes` reports the codec frontend's pixel formats filtered
by the selected device profile, together with the minimum and maximum surface
dimensions, supported memory types (`VA`, `DRM_PRIME_2` and `DRM_PRIME_3`) and
the decoder, display and export usage hints. `vaGetSurfaceAttributes` fills a
caller-supplied legacy attribute list from the same data and marks unsupported
attributes or formats with `VA_SURFACE_ATTRIB_NOT_SUPPORTED`. DRM format
modifiers are not queried: libva defines `VASurfaceAttribDRMFormatModifiers`
as a write-only creation attribute, while surfaces still accept a modifier
list on creation or import and report the chosen modifier on export.

`vaGetConfigAttributes` reports `VAConfigAttribRTFormat`,
`VAConfigAttribMaxPictureWidth`, `VAConfigAttribMaxPictureHeight`,
`VAConfigAttribDecSliceMode` as `VA_DEC_SLICE_MODE_NORMAL` and
`VAConfigAttribDecProcessing` as `VA_DEC_PROCESSING_NONE`. Unsupported
attributes remain `VA_ATTRIB_NOT_SUPPORTED`. `vaCreateConfig` accepts normal
slice mode and no decode processing; other values return
`VA_STATUS_ERROR_INVALID_VALUE`, and unknown attributes return
`VA_STATUS_ERROR_ATTR_NOT_SUPPORTED`.

An accepted picture write stores a structured error record on the
surface, with an error type and coarse macroblock fields, alongside its
completion fence. A successful write clears it. `vaQuerySurfaceError` returns
a driver-owned array terminated by `status = -1`: firmware decode errors map
to `VADecodeMBError`, other failed submissions to `VADecodeReset`, and a
surface without an error returns only the terminator. A failed write remains
unusable as a reference and for export. `vaQuerySurfaceStatus` reports
`VASurfaceReady` once operations complete, while `vaSyncSurface` and
`vaSyncSurface2` return `VA_STATUS_ERROR_DECODING_ERROR` for an error result;
`vaSyncSurface2` still reports `VA_STATUS_ERROR_TIMEDOUT` while the completion
fence is pending.


### Synchronous first implementation

1. **Begin.** Under the context lock, open one picture, pin its target and
   call the adapter's `begin`. Leave existing contents and storage intact.
2. **Render.** Call `process_buffer` for each buffer in order. Copy slice
   parameters and bytes across calls. Resolve and pin references, recording
   their generations. Never retain pointers into VA buffers.
3. **Prepare.** Run `finish`. For MPEG-2, validate complete slices, preserve
   start codes exactly once and record the terminal offset before adding the
   firmware trailer. Include the trailer in stream length as in
   [mpeg2_fill_slices](../tests/mpeg2_ts.c).
4. **Reserve.** Lock the unique participating surfaces in stable order
   across contexts. Recheck reference generations, readiness, layout and
   decoder association. Check the backend’s cross-context policy. Prepare
   storage and bindings. A pre-submit failure preserves the old generation,
   storage, result and weak writer link.
5. **Submit and wait.** Call `decode` once to queue reconstruction and
   any required conversion. Place the job completion release on the final
   engine in the chain. Wait once in `vaEndPicture` on the job's completion
   semaphore and check available hardware status before publishing success.
6. **Retire.** After an accepted write, advance the generation and record
   the writer and durable result. Mark failed writes unusable as references.
   Release surface locks and picture pins after completion. A picture that
   completes but fails firmware status checks returns the error without
   closing the channel. On a wait timeout or partial submission failure,
   stop only channels that may have queued work using RM
   `NVA06F_CTRL_CMD_STOP_CHANNEL` with `bImmediate`; destroy the decoder after
   a successful stop. If RM cannot confirm the stop, quarantine the decoder
   channels, workspace and every GPU-visible surface storage until RM client
   teardown. Abort unfinished pictures without submitting. No worker thread
   is required.

Use the context lock before surface locks. Never hold the display or pool
lock across RM calls or GPU waits. `vaRenderPicture` looks up a buffer under
the driver lock, takes its per-buffer lock, releases the driver lock and
parses the data under the buffer lock. Buffer metadata, mapping and
destruction serialise on that lock without blocking unrelated display
operations. `vaSyncSurface` serialises with an active write and returns its
stored result. A status query can conservatively report rendering when the
surface lock is busy. Neither needs to reread a recycled hardware semaphore.

### Asynchronous foundation (step 1)

The job and fence foundation is now in place:

- `video/job.{c,h}` defines `nv_job`, its registry, pinned surfaces/storages, target and reference generations, stage fences, and backend retire/release hooks. Jobs pin a context reference.
- Surfaces track `content` (`EMPTY`, `PENDING`, `READY`, `FAILED`), `pending_job`, and generation. Writes publish pending state at submission and publish READY/FAILED only when the matching target generation retires. Storage fences are assigned per role: decode/display storages receive the decode-stage fence, while presentation storage receives the final output fence.
- `nv_decoder_ops.decode` now builds and queues commands without waiting. A separate `retire` callback validates firmware status and commits codec state after completion. All NVDEC and MSPDEC backends have been split accordingly. `nv_va_submit_picture()` always returns after queueing and publishing pending state.
- `vaSyncSurface`/`vaQuerySurfaceStatus` understand pending job tokens and retire through the registry when needed.
- `nv_channel` tracks one completion fence per ring entry. Entries are reclaimed from GPU release fences rather than `GPGet` (which is unavailable on Blackwell), including conservative sweeping of fence-less setup entries after a later fenced entry completes. Token-based reservations provide `-EAGAIN` backpressure and `channel_reserve_wait()` waits outside surface locks. NVDEC/MSPDEC submissions consume reserved slots and cancel unused reservations on failure.
- Decoder input workspaces come from a decoder-owned pool (`video/input.{c,h}`). All NVDEC and MSPDEC backends acquire a job-owned input, which returns to the pool after retirement instead of remapping every frame. Failed-channel quarantine can detach an in-use input into the decoder guard so its mappings stay alive until RM teardown.
- Auxiliary allocations are refcounted (`video/aux.{c,h}`) and pinned by each job that uses them. Growing aux replaces the decoder's current allocation without freeing old mappings still in use by in-flight jobs. Detached decoder guards and quarantine nodes retain aux references until RM teardown. VP9 no longer writes its shared scratch from the host: a per-context worker clears the segmentation buffers (or the whole allocation on layout changes) with copy-engine constant-zero fills after the preceding decode fence. AV1 stages its CDF seed copies and segmentation-map copies or clears in its own per-context worker after the preceding decode fence.
- All NVDEC and MSPDEC backends use the asynchronous submit path: MPEG-2, MPEG-4, VC-1, H.264, HEVC, VP8, VP9 and AV1, including the Kepler MSPDEC paths. `vaEndPicture` returns after queueing and publishing pending state; retirement is triggered lazily by `vaSyncSurface`/status queries.
- MPEG-4, VC-1, H.264 and HEVC need no host worker. Their persistent picture scratch, history and co-located motion buffers live in the job's pinned auxiliary allocation, and the single NVDEC or MSPDEC reconstruction channel executes queued jobs in submission order. VC-1 MSPDEC also keeps its persistent 256-byte MSVLD parser bucket and three-units-per-column MSPDEC history there, matching libnvcuvid's decoder-lifetime allocation and keeping queued field pairs from resetting parser state. H.264 and HEVC state tails preserve DPB positions, picture-slot assignments and field-pair state until retirement. Each job owns its input mapping and stage fences, while later auxiliary growth leaves older mappings pinned by their jobs. VP8 similarly pins its probability and history context, sized for the 4096-pixel maximum width (`0x24b00` bytes); the host seeds it once at open and firmware updates it in submission order.
- VP9's remaining host dependency is resolved by a per-context probability worker. Each queued VP9 job waits on a host-gate semaphore in its NVDEC command stream. The worker waits for the preceding job's decode fence, reads its symbol counts, adapts that frame's entropy context, parses the next compressed header and writes the next input probability table and descriptor, then releases the host gate through the CPU-mapped semaphore. Submission can therefore queue multiple jobs without waiting for GPU completion. The NVDEC completion release writes a four-word semaphore structure, so the decoded, copied, cleared and host-gate fences occupy separate four-word groups in the shared semaphore.
- AV1's NVDEC firmware updates the frame CDF itself, so its worker does no probability parsing. Each queued AV1 job waits on the same host-gate semaphore. The worker waits for the preceding decode fence, copies the primary-reference or default CDF seed into the job's probability table and auxiliary slot, copies an inherited segmentation map or clears the destination, and releases the gate. It uses the job's pinned auxiliary allocation, so aux growth while earlier jobs are queued does not invalidate references. Per-frame scratch is initialized in the job-owned input workspace instead of a decoder-global cache.
- VP9 and AV1 share the generic job worker in [video/job_worker.{c,h}](../src/va/video/job_worker.h): queue push/pop, strong job references, predecessor-fence waiting, host-gate release, stop/join and queued-job draining. Backend callbacks supply only codec-specific prepare and finish work.
- Jobs record strong dependencies on pending producer jobs (including second-field targets). Retirement recursively retires producers first; a failed producer fails dependent queued jobs without committing their own codec state. Dependency references are dropped after retirement so long streams do not retain old jobs.
- H.264 (legacy, application-8 and MSPDEC), HEVC, VP9 and AV1 track a weak per-decoder state tail. Submissions read the latest queued job's finalized `next_state` or the committed state when idle, add an implicit dependency on the previous tail, and successful retirement commits `next_state`. Failures leave committed state unchanged and propagate through the chain. For VP9 this covers the deterministic segmentation-map and motion-vector ping-pong bindings, loop-filter data and workspace geometry; entropy contexts are owned by the probability worker. For AV1 it covers the reconstruction slot entries, layout identity and LRU counters; the worker owns the host-staged CDF and segmentation contents. Frontend matrix/field-pair state is already published at submission by `codec->release`.
- `vaGetImage`, `vaExportSurfaceHandle`, and `vaQuerySurfaceError` retire a pending surface write outside the surface lock before inspecting content or copying/exporting it. The shared `nv_va_surface_lock_ready()` helper re-locks and returns only when no pending generation remains.
- Context destruction drains all jobs belonging to that context, and driver termination drains all remaining jobs before pools and RM teardown. Teardown waits for completion fences and retires normally; a timeout/failed channel cancels affected channels, publishes failure, and quarantines the job's pinned surfaces, storages, input and decoder guard until RM client teardown.

### Storage reservations

Each job pins each distinct `nv_surface_storage` it uses once. Prediction
slots retain their indices, including duplicates. Each storage pin records
the combined reads and writes by reconstruction and presentation. The job
registry mutex protects the active access lists on storage. Submission
checks and reserves the entire set under that mutex while it holds the
ordered picture locks. It releases the registry mutex before calling the
backend. No fence wait or retirement runs under the registry mutex.

Independent readers can overlap. A conflicting reservation from another
context returns `VA_STATUS_ERROR_SURFACE_BUSY` before queueing. Same-context
decode accesses use channel order. Copy and MSPPP operations follow their
own reconstruction, but the next decode can overtake them. Before decoding
over a presentation source or reading a presentation destination, check
the earlier job's completion fence. If it is incomplete, pin the earlier
job, discard provisional bindings and unlock the surfaces. Wait up to
two seconds for that job, then revalidate and replan under the locks.
This rule covers driver jobs sharing a storage object. It
does not track external DMA-BUF users or separate imports of the same fd.

Failed submissions release provisional reservations. Registered jobs
release them at retirement even if a worker or dependency still pins the
job. If cancellation cannot establish GPU quiescence, quarantine pins
the exact allocations and blocks further job reservations on them until
driver teardown.

Cross-context prediction requires an explicit backend opt-in for the
consuming picture. The surface records the producer codec alongside the
writer ID so validation does not need a live producer context. Only
VP9 inter pictures opt in. Every foreign reference must come from the
same codec and device. Error-resilient pictures can reference a pending
producer. Submission snapshots the writer job IDs under the surface locks,
drops those locks and retires each distinct pending writer before starting
the consumer. The consumer context stays locked. A nonblocking producer
lock avoids deadlock for simultaneous opposite-direction submissions and
returns `VA_STATUS_ERROR_SURFACE_BUSY` on contention. A producer failure
or timeout stops the submission before any consumer commands are queued.

Each planning attempt rechecks the writer IDs and requires complete
reconstructions in `NV_CONTENT_READY` with no pending job or decode error.
Normal layout checks and storage reservations still apply. No foreign job
enters the consumer’s retirement dependency list.

VP9 surfaces retain a reference to CPU sequence history and the unique
job ID of their last write. Each refreshed VP9 slot records that ID.
The producer owns the history exclusively through retirement and worker
shutdown. A fresh decoder can claim the drained sequence for a resized
inter picture when all three selected slots match. Surviving surfaces
therefore carry updates even from pictures that refreshed no slots.
Error-resilient inter pictures can start fresh with completed pixels.
Replacing a reconstruction drops its history reference.

### Later asynchronous submission

Keep a durable completion record for every waiter before recycling a slot. The
[RM wait](../src/va/rm/semaphore.c) and GPU semaphore acquires use
greater-or-equal comparisons (wrap-aware on CA6F/C56F), but a fence still
retains its timeline reference and a written
value cannot be overwritten while a waiter may still observe it. The
timeline and fence sketches above apply to this stage. Surface and image
objects already record their latest write fence: `vaSyncSurface` waits on
the surface fence, while `vaGetImage` acquires it before copying and waits
on its own image/copy completion fence before returning CPU-visible pixels.
A late conversion to presentation storage is itself a write and updates the
surface fence.

## Destruction and failure paths

### `vaDestroyContext`

1. Mark the context closing and remove its public ID. Wait for active API
   calls to leave, cancel any unfinished picture, then drain accepted jobs
   before releasing storage. Outstanding reads on other channels must retain
   their own references to any storage they still use.
2. Pin a snapshot of the live surface pool, then check each surface under its own lock. Drop the snapshot pins after the scan.

   ```c
   if (surface->decoder == ctx->decoder)
       surface->decoder = NULL;
   ```

   Only the last writer matches. If another decoder has overwritten the
   surface, leave its association alone. Clear any extra context-owned
   metadata links here as well. Detached surfaces must clear their weak
   link on removal from the pool. Preserve `producer_ops` and
   `present_info` for late export.
3. Release reference slots, codec state, the reusable job, completion semaphore,
   scratch and channel resources. Destroy the context lock and free the
   context. No code may retain a borrowed decoder pointer across unlocking
   without pinning it first.

The scan costs O(number of live surfaces) only at context destruction.
Clearing the pointer invalidates decoder-specific associations. It preserves
pixels, results and exported fds. Free detached auxiliary allocations after
drain.
A CPU upload or external write also invalidates prior decode metadata.
Where external writes cannot be observed, require fresh decode state
before accepting the surface as a codec reference again.

### `vaTerminate` and exceptional exits

Block new calls and wait for active API users. Drain all decoders while the
copy channel and device remain available. Drain any remaining copy work
before releasing its inputs. Destroy contexts using the same
path as above, then images, remaining VA buffers, surfaces and configs.
Close the copy channel, release mappings and RM objects, close owned fds, destroy pools
and locks, and clear driver data. Never close fds returned to clients.

Constructors unwind acquired resources in reverse order on failure.
A timeout is not proof that DMA has stopped. `NVA06F_CTRL_CMD_STOP_CHANNEL`
disables and unbinds a channel, removes it from its runlist, force-preempts
it when busy and falls back to a channel reset if preemption times out. If
that control fails, mark the affected channel failed, fail queued
dependencies and quarantine the decoder channels, workspace and referenced
surface storages until RM client teardown establishes quiescence. Verify
the RM failure path before enabling recovery or reuse.

Each GPU mapping is also a node in its VA space mapping list, linked by
address. Detaching a decoder or moving a guard into quarantine must relocate
those nodes with `rm_memory_gpu_move`. Copying an `rm_gpu_mapping` by value
and clearing the source leaves stale list links; a later surface teardown
walks them and crashes.

A blocked host-semaphore acquire needs a hardware failure path. On the GTX
760 with 470.256.02, `STOP_CHANNEL` with `bImmediate` on a stalled MSPDEC
reconstruction channel busy-spun in the kernel, returned success, and left
later `NVA06F_CTRL_CMD_GPFIFO_SCHEDULE` calls returning `NV_ERR_BUSY_RETRY`
until reboot. The missing piece was the channel allocation flag
`NVOS04_FLAGS_CHANNEL_PBDMA_ACQUIRE_TIMEOUT` (bit 27): without it, a failed
host acquire waits forever. With that flag, the acquire fails after about
2 seconds and raises a robust-channel error. Host acquires also enable the
architectural acquire-switch bit (`SEMAPHORED_ACQUIRE_SWITCH` on C06F,
`SEM_EXECUTE_ACQUIRE_SWITCH_TSG` on CA6F), matching vendor submissions, so a
waiting channel yields instead of monopolizing the channel. With both set,
stopping stalled single or all three Kepler video channels, as well as
abnormal client exit with a blocked channel, recovered cleanly on the GTX
760. The completion semaphore slots are CPU-mapped, so a diagnostic or
recovery path can also release a blocked dependency with
`rm_semaphore_write`, but the normal pipeline should rely on the timeout.

## Reuse from nvidia-vaapi-driver

The links below pin the [existing driver][old] at the revision reviewed.
Preserve its [licence notice][license] with adapted source.

| Existing work | Carry forward | Change for direct submission |
|---|---|---|
| [VA dispatch and config queries][backend] | Entry point registration, profile mappings and client-facing error behaviour | Split by object type. Replace CUVID capability queries with device and codec checks |
| [Codec registration and format types][types] | Per-codec handlers and plane descriptions | Add explicit init, begin, render, end and destroy hooks. Centralise geometry in the format tables |
| [H.264][h264] and [HEVC][hevc] | Slice grouping, scaling lists, reference ordering and HEVC recovery of `NumDeltaPocs[RefRpsIdx]` | Feed codec fields into shared builders. Test truncated slices and multiple data buffers |
| [AV1][av1] | Order hints, tile sizing, OBU boundaries, tile offsets and frame-size overrides | Check assumptions about complete frames against actual client buffers |
| [VP9][vp9] | Inventory of missing VA fields and extra header parsing | Establish which fields the firmware parser still needs before retaining a software parser dependency |
| [DRM helpers][drm] | NVIDIA fd identification and modeset checks | Match the RM GPU by device identity and retain any presentation hint separately |
| [Logging][backend] and [statistics][stats] | Keep `NVD_LOG`, `NVD_LOG_VERBOSE`, `NVD_STATS`, `NVD_STATS_LOG` and explicit `NVD_GPU` selection | Count live and peak VRAM by purpose, imported storage separately, native exports, GPU copies, host downloads, stalls and errors |

Replace the linked-list object lookup, CUVID picture-index eviction and
resolve thread with pools, codec-local slots and submission completion.
Leave CUDA loading, EGLStream backend selection and single-buffer overrides
behind. Defer video processing. Test actual device access under browser
sandboxing before deciding whether any initialisation override is needed.

### Browser memory pressure

Keep `NVD_MAX_INSTANCES` as an optional process-wide driver instance limit
initially. The existing guard was introduced because pages with dozens of
video elements could exhaust memory. It counts driver instances, so many
contexts on one display can still consume substantial VRAM. Reserve a slot
under a process lock, roll it back on every initialisation failure and
release it once on termination.

Compare the old and new drivers on pages with dozens of concurrent videos.
Include paused elements, repeated navigation, multiple contexts per display
and pools of 16–32 surfaces. Measure peak and retained memory separately
for pixels, aux, context scratch and linear presentation copies. Check
failure cleanup under allocation pressure. Native export may reduce memory
enough to retire the limit. Decide from those measurements.

## Regression strategy

Generate each moving fixture once. Use the same encoded bytes for three
runs and compare both hardware paths to an independent software reference.

| Run | Exercises | Compare |
|---|---|---|
| Software decoder | Reference output in display order | Record dimensions, frame count and full-precision planes |
| Historical direct compatibility tester (removed) | Fixture parser, shared descriptor builder, RM and native EGL | Checked every displayed frame against the reference |
| FFmpeg through the VA driver | VA translation, object lifetimes and the same shared backend | Check every downloaded frame, then independently test exported DMA-BUFs with EGL |

Record the actual driver and GPU, verify hardware decode was selected and
report skips separately from passes. Match display order, visible crop,
bit depth and colour range. Use exact plane comparisons where normative,
document codec tolerances otherwise and keep EGL colour conversion checks
separate. A VA-only failure suggests inspecting translated pictures and
export or download first. A shared failure warrants checking the common
descriptor and RM path. Use the old driver for behavioural comparisons.

Port the existing [AV1 size override][size], [picture index reuse][reuse],
[render node selection][node] and [detached backing reimport][import] tests.
Preserve externally observable expectations, including fd ownership across
teardown, while removing dependencies on CUVID slot counts. Add an Optimus
matrix covering Intel and NVIDIA input fds, native and Intel importers,
and repeated writes after a single export. Verify native runs report zero
presentation copies and that reference-only surfaces never allocate a
linear output.

### FFmpeg hardware check

On a system with NVIDIA DRM modesetting, the GL development files and
FFmpeg VA-API support, run the following from the repository root.
Meson generates the MPEG-2 streams and references on demand. Reference
generation needs a working VDPAU display. EGL checks run headlessly.

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-mpeg2
```

Client DMA-BUF import is checked with `meson test -C build --suite regression-import`.
Its interposer passes GBM allocations (16-GOB block-linear NV12) and freshly
exported NV12/P010/P012 surfaces through `vaCreateSurfaces` while FFmpeg
decodes into them and downloads the frames for byte comparison.

The test loads the local driver, uses FFmpeg's `hwmap` filter to export
each output in display order, and intercepts `vaExportSurfaceHandle` in
the test process. It imports both layers with the returned pitches, offsets
and modifier. The test repeats each stream with a 1920×1080 context and
704×448 surfaces. Import the full exported dimensions into EGL and compare
only the 640×360 visible rectangle. Only the test reads textures back.

In padded runs the test allocates and exports a pool of 16 composed NV12
images before `vaCreateContext` and supplies FFmpeg's later targets from
that pool. The separate-layer export must preserve the DMA-BUF identity,
modifier, pitches and offsets. EGL samples the original retained fds. On R470, linear luma could not bind as `GL_TEXTURE_2D`.
The linear test samples both planes with GLES external textures and
compares the visible bytes against the VDPAU output.

On the three-GPU test machine, the GTX 760 is NVIDIA minor 1 on
`renderD130`, the GTX 1060 is minor 0 on `renderD129`, and Intel is
`renderD128`. Adjust the identifiers for other systems. `NVD_GPU` selects
the decoder and the render node selects the EGL importer. `NV_TEST_LINEAR`
affects only the verifier.

```sh
meson configure build -Dtest_routes=1@130+linear,0@130+linear,1@129+linear,1@128+linear,0@128+linear
meson test -C build --suite regression-mpeg2
```

The same-GPU GTX 760 path exports native block-linear NV12 with modifier
`0x03000000004fe011`. Cross-GPU and Intel destinations use linear DMA-BUFs.
Both configurations matched all 36 frames of each fixture on each GPU.

On R470.256.02 all six decode and display combinations also matched the
following progressive MPEG-2 I/P/B streams in display order. These were
temporary `testsrc2` streams at 30 fps with `-g 12 -bf 2 -q:v 4` and
VDPAU NV12 references generated on the RTX 5070. For these additional
checks the EGL verifier was compiled with the corresponding visible
dimensions and frame count. Only the standard 640×360 tests exercise the
padded pool and early export.

| Coded picture | Frames per route | MSPDEC ring |
|---|---:|---:|
| 1920×1080 | 36 | 2 MiB |
| 3840×2160 | 12 | 8 MiB |
| 4032×4048 | 6 | 16 MiB |

| GPU | Driver | NVDEC | NV12 modifier |
|---|---|---|---|
| GeForce GTX 760 → GTX 760 | 470.256.02 | `95B1` + `95B2` + `90B3` | `0x03000000004fe011` local VRAM |
| GeForce GTX 760 → GTX 1060 | 470.256.02 | `95B1` + `95B2` + `90B3` | Linear RM system memory (previously tiled in framebuffer tests) |
| GeForce GTX 1060 → GTX 760 | 470.256.02 | `C2B0` + `C1B5` | Linear RM system memory (previously tiled in framebuffer tests) |
| GeForce GTX 760 → Intel HD 4600 | 470.256.02 | `95B1` + `95B2` + `90B3` | Linear system memory |
| GeForce GTX 1060 → Intel HD 4600 | 470.256.02 | `C2B0` + `C1B5` | Linear system memory |
| GeForce GTX 1060 6GB | 470.256.02 | `C2B0` | `0x03000000004fe011` |
| GeForce RTX 5070 | 620.85.02 | `CFB0` | `0x0300000000606011` |

On GP106 with R470, `glGetTexImage` returned zeros for these imported
textures. Binding the texture to a framebuffer with `GL_FRAMEBUFFER` and
using `glReadPixels` produced the expected bytes. Binding only
`GL_READ_FRAMEBUFFER` also produced a mismatch on that setup.
The VA driver uses one synchronous job per context. FFmpeg probes
`vaDeriveImage`, which remains unsupported.

To exercise decoding and export alone, select the same render node for
both devices. FFmpeg may be unable to derive a DRM device from VA-API.

```sh
node=/dev/dri/renderD128
LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$PWD/build" \
ffmpeg -xerror -init_hw_device "drm=out:$node" -filter_hw_device out \
    -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
    -i build/tests/fixtures/mpeg2-ipb.ts -vf hwmap=mode=read,format=drm_prime -f null -
```

### Additional lifecycle and hardware tests

- Export once before decoding several frames into separate reconstruction
  and presentation storage. Check one queued conversion per frame, zero
  standalone `present` calls and no host wait between decode and conversion.
  Verify each frame through the original exported fd.

- Decode into private storage, destroy the context and export twice.
  Verify both images and count exactly one conversion. Repeat with directly
  exportable storage and expect zero conversions. Inject a late conversion
  failure and verify a retry presents the original reconstruction.

- Allocate surfaces before creating two independent NVDEC channels. Decode
  H.264 and HEVC concurrently, swap target pools at stream boundaries,
  allocate more surfaces mid-stream and compare native EGL output.
- Destroy A after B has overwritten one of A's surfaces. Check that B's
  association survives, A's remaining links are null and completed images
  still export. Repeat with a recycled context ID.
- Queue a reference read on A followed by an overwrite on B. Force delayed
  completion, decode failure and cancellation. Check status and generation.
- Establish worst-case aux sizes, indexed motion-vector addressing, AV1
  inherited-state lifetime and the actual accessible extent of exported fds.
- Exercise imported surfaces, repeated exports, partial allocation failures
  and termination with live objects. Check RM handles, mappings and fd
  counts across repeated create/destroy cycles on Pascal and Blackwell.
- Run `meson test -C build/backend --suite fault` to stall a live NVDEC
  channel with an unsatisfied host acquire, observe the 2 s wait timeout,
  confirm `STOP_CHANNEL` stops it without quarantine and verify a fresh
  channel completes a host release. Verified on RTX 5070 with 620.85.02 and
  GTX 1060 with 470.256.02. `rm-timeout` skips Kepler MSPDEC because it tests
  the NVDEC submission path; separate GTX 760 probes with 470.256.02 verified
  that channel acquire-timeout and acquire-switch bits make stalling and
  stopping the single MSPDEC reconstruction channel or all three Kepler video
  channels recover cleanly, including after abnormal client exit.

[old]: https://github.com/elFarto/nvidia-vaapi-driver/tree/c599fb8790d0bdaadf4f695bd52be6ce61962af9
[license]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/COPYING
[backend]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/vabackend.c
[types]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/vabackend.h
[h264]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/h264.c
[hevc]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/hevc.c
[av1]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/av1.c
[vp9]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/vp9.c
[drm]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/backend-common.c
[stats]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/stats.c
[size]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_av1_frame_size_override.sh
[reuse]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_picture_index_reuse.sh
[node]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_render_node_selection.sh
[import]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_detached_backing_reimport.c
