# Client-allocated DMA-BUFs as NVDEC surfaces

**Result.** On GeForce RTX 5070 (GB205, CFB0), Linux driver 615.78.08,
NVDEC can decode into an NV12 buffer allocated by NVIDIA GBM on the same
GPU. The same storage works as a reference and as an EGL image. The
decoder needs the actual layout before it can use the memory safely.

## Chromium's two import paths

[Chromium's decoder](https://github.com/chromium/chromium/blob/main/media/gpu/vaapi/vaapi_video_decoder.cc#L486)
passes a frame resource to its [VA wrapper](https://github.com/chromium/chromium/blob/main/media/gpu/vaapi/vaapi_wrapper.cc#L2492-L2546).
In the upstream source inspected, the PRIME 2 path is gated on Intel iHD,
Chromium's fake driver or Mesa Gallium, unprotected content and an explicit
modifier. A separately identified NVIDIA implementation should expect
legacy PRIME if it reaches this code. Check the actual Chromium build and
log the memory type at the VA entry point.

* [PRIME 2](https://github.com/chromium/chromium/blob/main/media/gpu/vaapi/vaapi_wrapper.cc#L493-L526)
  provides a composed layer and an object entry per plane. Each entry
  carries a modifier. Different fd numbers can refer to the same storage.
* [Legacy PRIME](https://github.com/chromium/chromium/blob/main/media/gpu/vaapi/vaapi_wrapper.cc#L534-L591)
  supplies fd 0 for the whole frame, plane offsets and pitches, and no
  modifier. A missing modifier is **unknown**. Explicit linear is a
  different case.

The [nvCreateSurfaces2 implementation in nvidia-vaapi-driver](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/vabackend.c#L1806)
calls [parseSurfaceImportAttributes](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/vabackend.c#L1403).
Its PRIME 2 handling flattens pitches and offsets, drops object indices
and modifiers, and adds object sizes. That can count a shared allocation
twice. [createImportedBackingImage](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/vabackend.c#L1604)
can recognize an existing backing or try mmap and CUDA. A direct decoder
should retain the per-object and per-plane metadata and validate it before
creating an RM mapping.

## What the allocation tells us

These are actual NVIDIA GBM NV12 allocations, with one object shared by
both planes. `gbm_bo_create` with rendering usage selected the last row
for 284×160. The first three used explicit modifiers.

| Modifier | NVDEC gob_height | Pitch (bytes) | UV offset (bytes) | Object bytes | Native EGL comparison |
|---|---:|---:|---:|---:|---|
| `0x0300000000606011` | 0 | 320 | 65536 | 131072 | 223/223 |
| `0x0300000000606012` | 1 | 320 | 65536 | 131072 | 223/223 |
| `0x0300000000606013` | 2 | 320 | 65536 | 131072 | 223/223 |
| `0x0300000000606014` | 3 | 320 | 131072 | 196608 | 223/223 |

The first three rows are indistinguishable to a legacy PRIME client.
Reimporting via `gbm_bo_import(GBM_BO_IMPORT_FD)` returned EINVAL on
these NV12 buffers. GEM object identification reports the backing type.
The tested NVKMS export returns a memory handle without the GOB height.
Inferring the layout from size or from another GBM allocation is unreliable.

Allocation-only probes at 640×360 and 1920×1080 also selected the 16-GOB
modifier, with UV offsets 262144 and 2228224 respectively. Linear allocations
were possible too. This GBM backend did not produce P010 or P012 with the
flags and modifiers tested. High-bit-depth client import remains unverified.

## From a client fd to GPU virtual memory

1. Keep a reference to each DMA-BUF for the lifetime of the imported
   surface. Treat incoming fds as borrowed. Open a separate DRM render
   node fd for the selected GPU, as in `nv_drm_open_render_node` in [src/va/drm/device.c](../src/va/drm/device.c).
2. Use `drmPrimeFDToHandle` on that DRM file for every referenced object.
   Coalesce equal GEM handles on that file. Close each distinct GEM handle
   once. Check the actual DMA-BUF length, plane bounds and layout before
   submission. The tested path requires one shared NV12 object.
3. Call `DRM_IOCTL_NVIDIA_GEM_IDENTIFY_OBJECT` and require
   `NV_GEM_OBJECT_NVKMS` for this path. A foreign PRIME object may be a
   different GEM type. The following steps apply to NVKMS memory.
4. Open a fresh `/dev/nvidiactl` fd with `O_RDWR | O_CLOEXEC` and attach
   the selected GPU with `NV_ESC_ATTACH_GPUS_TO_FD` as in
   [the export helper](../src/va/drm/dmabuf.c). Pass this temporary fd in
   [NvKmsKapiPrivExportMemoryParams](../open-gpu-kernel-modules/src/nvidia-modeset/kapi/interface/nvkms-kapi-private.h#L57).
   Export the GEM memory into it using the
   [DRM ioctl](../open-gpu-kernel-modules/kernel-open/nvidia-drm/nvidia-drm-gem-nvkms-memory.c#L566).
   [NVKMS](../open-gpu-kernel-modules/src/nvidia-modeset/kapi/src/nvkms-kapi.c#L1871)
   exports an RM object. The original DMA-BUF fd cannot substitute for
   the temporary control fd in the next step.
5. [Import the RM object](../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/src/os.c#L2860)
   into the decoder's client under its device. The core calls below assume
   a validated GEM handle and attached control fd. The caller owns cleanup
   on all paths.

```c
struct NvKmsKapiPrivExportMemoryParams params = { .memFd = temporary_ctl };
struct drm_nvidia_gem_export_nvkms_memory_params request = {
    .handle = gem,
    .nvkms_params_ptr = (uintptr_t)&params,
    .nvkms_params_size = sizeof params,
};
if (drmIoctl(drm, DRM_IOCTL_NVIDIA_GEM_EXPORT_NVKMS_MEMORY, &request))
    return -errno;

NV0000_CTRL_OS_UNIX_IMPORT_OBJECT_FROM_FD_PARAMS in = {
    .fd = temporary_ctl,
    .object = {
        .type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM,
        .data.rmObject = {
            .hDevice = rm->device, .hParent = rm->device, .hObject = handle,
        },
    },
};
int rc = rm_control(rm->ctl, rm->client, rm->client,
                    NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD, &in, sizeof in);
if (rc)
    return rc;
return channel_map(channel, in.object.data.rmObject.hObject, object_bytes,
                   DMA_DEFER_TLB | DMA_4KB, &gpu_va);
```

6. Close the temporary control fd after RM import. Invalidate the channel
   TLB after mapping. Use the imported GPU VA, plane offsets, pitches and
   modifier-derived GOB height for output and references. Retain the
   mapping while referenced or in flight. Wait for completion before
   releasing it. The client can sample the original DMA-BUF directly.

## Scope and admission checks

An isolated test build used separate GBM and decoder DRM file opens,
imported both plane fds and checked that their GEM handles matched. It
released the allocating BO and kept a duplicate of the original DMA-BUF
for EGL. NVDEC wrote to imported storage. No re-export or pixel copy was
needed. The [284×160 tests](nvdec-small-surfaces.md) covered MPEG-1/2,
MPEG-4 Part 2, H.264, HEVC, VC-1, VP8, VP9 and AV1 in 11 NV12 cases.
VC-1 used an intra picture and skips. The tests waited on the decoder
fence and compared rendered RGB with the reference. This was a GBM
simulation of client allocation, not a live Chrome session.

For a zero-copy implementation:

* Prefer a Chromium change to send PRIME 2 with explicit modifiers.
  Legacy import is viable when a known backing can be matched by identity
  or there is a reliable allocation contract. Otherwise reject unknown
  layouts instead of guessing. Never silently allocate a replacement for
  a requested external surface.
* Validate layer formats, object indices, actual lengths, pitch, alignment
  and non-overlap including coded dimensions and full padded blocks.
  Enforce codec-specific address units and shared layout constraints on
  references. Check the complete modifier against the GPU's page kind,
  generation, sector layout and supported compression mode before deriving
  `gob_height = (modifier & 0xf) - 1`. Only codes 0–3 passed here.
* Treat linear, foreign-device, genuinely disjoint and compressed surfaces
  as unverified for this direct path. A successful mapping alone does not
  establish that the decoder can produce the requested layout.
* Coordinate producer completion, decoder writes and consumer reuse.
  The serial test did not establish implicit DMA-BUF fencing for raw RM
  submissions or Chrome sandbox compatibility. Cache mappings per live
  allocation and track reference and display lifetimes independently.
## VA-API implementation status

The VA driver accepts `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2` and
`DRM_PRIME_3` descriptors through `vaCreateSurfaces`. It supports composed
and separate layers, one shared object or two per-plane objects, and maps
the referenced objects through the NVIDIA render-node GEM/NVKMS/RM import
sequence above. It duplicates the client fds, checks the actual DMA-BUF
length, plane pitches, offsets, object bounds, GOB-aligned padded rows and
non-overlap, and checks the full uncompressed NVIDIA modifier against the
decode GPU's page kind, generation and sector layout. Block heights of
2, 4, 8 and 16 GOBs (modifier low nibble 1–4) are accepted.

Local block-linear VRAM whose modifier matches the decode device and whose
GOB height is within the backend's accepted range is promoted to NVDEC
reconstruction directly. Other block heights and linear NV12 storage use the
device copy context from a private two-GOB reconstruction; the compact H.264
application-8 setup currently uses the copy path above two GOBs until its
GOB-height field is established. Imported storage remains exportable by
duplicating the retained client fds. Legacy PRIME without modifiers is
rejected rather than guessing a GOB height.

The `regression-import` suite verified the local RTX 5070 (GB205, 620.85.02)
with GBM 16-GOB NV12 H.264/HEVC/AV1 and exported NV12, P010 and P012
surfaces, including split-plane and separate-layer exports. All checked
frames matched FFmpeg software through `vaGetImage`/`hwdownload`. Pascal,
Kepler and foreign-fd client imports still need hardware verification.
