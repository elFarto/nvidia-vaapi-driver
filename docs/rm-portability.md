# RM portability from GB205 / 615.78.08 to GTX 1060 / 580.196.11

The important split is between the **driver ABI** (how to send RM a request)
and the **channel class** (how to submit work). A Blackwell card on R580
also needs the R580 channel structure. A Pascal card needs its own submission
path even when the RM ioctl number and size match.

The [580.196.11 product list](https://download.nvidia.com/XFree86/Linux-x86_64/580.196.11/README/supportedchips.html)
includes multiple GTX 1060 PCI IDs, including 1C02, 1C03 and 1B83.
Select by reported classes and engines. A product name alone is ambiguous.
Pascal uses the proprietary kernel module. NVIDIA's
[R580 open module source](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/580.196.11)
targets Turing and later. Its headers are evidence about the user ABI,
not proof that a Pascal device accepts a given allocation. The following results include a live GTX 1060 test.

## What the decoder actually varies

The same executable passed 13 common fixtures on each GPU. All 269 displayed
frames per GPU matched the corresponding VDPAU reference through native
NV12 EGL with zero differing RGB pixels. The comparison covers MPEG-1,
MPEG-2, MPEG-4 Part 2, H.264, HEVC, VC-1 and VP9 Profile 0. These results
apply to the fixture sizes and features in the [coverage matrix](nvdec-codec-coverage.md).

| Decision | GP106 on 580.196.11 | GB205 on 615.78.08 | Selection |
|---|---|---|---|
| GPU name control size | 132 | 68 | ABI probe in [rm_abi.c](../tests/rm_abi.c) |
| Channel allocation bytes | `0x170` | `0x178` | Driver ABI in [channel.c](../src/va/rm/channel.c), tracer layout in [rm_channel_580.h](../src/trace/rm_channel_580.h) |
| USERD ownership and work notification | C06F maps channel USERD and publishes GPPut | CA6F allocates USERD, publishes GPPut and writes a C661 token | FIFO class in [channel.c](../src/va/rm/channel.c) |
| Initial host fence | C06F SEMAPHOREA–D | CA6F SEM_ADDR_LO–SEM_EXECUTE | FIFO class, once per channel |
| Native NV12 layout byte | 0 | 9 | Decoder class, HEVC `reserved6` and VP9 `reserved5` |
| Intra-top and `0x4dc` scratch bindings | Omitted | Both bound | Decoder class, HEVC and VP9 |
| Host-parsed VP9 setup byte `0x108` | 0 | 6 | Decoder class |
| VP9 firmware parser experiments | Disabled | Enabled on moving single-tile streams | Historical compatibility path; the VA driver uses the host parser |
| Additional test coverage | Common suite | VP8, AV1 and VP9 Profile 2 | Historical compatibility-suite test flags; the current driver covers all profiles dynamically |
| Two-GOB NV12 modifier | `0x03000000004fe011` | `0x0300000000606011` | DRM GET_DEV_INFO at runtime |

[Profile selection](#profile-selection) checks driver ABI support separately
from the advertised channel and decoder classes. The tables above describe
live tests. The [Ampere profile](#ampere-rtx-3090-trace) is based on a
third-party capture and still needs a direct hardware run.

The former compatibility suite used one serial channel submission per codec.
It appended one six-word NVDEC release to the command slot, published the
GPFIFO entry and waited for the supplied value at fence offset `0x40`. It
allowed one outstanding picture, protecting descriptor and stream reuse, so
the MPEG-1/2 path could omit the vendor's separate slot acquire and release.
The current driver in [channel.c](../src/va/rm/channel.c) submits asynchronously
and tracks ring entries until their release point completes. A pipelined implementation must track each slot until the GPU
has finished reading it. Presentation and prediction can retain a surface longer.

Two experiments distinguish scratch placement from firmware inputs.
The [HEVC](hevc-nvdec.md) tests pass with the same larger scratch regions
on both GPUs. Clearing [VP9](vp9-nvdec.md) byte `0x108` on Blackwell
passed six fixtures but corrupted the multi-tile stream. Keep that byte
class-specific. The [RM layout checks](../tests/rm_layers.c) exercise both USERD ownership
modes and the channel wire layouts without a GPU. Only the two
combinations in the table have been run on hardware.

## Unified memory (zero-FB)

Zero-FB GPUs such as Grace-Blackwell/Grace-Hopper have no dedicated VRAM and
reject `NV01_MEMORY_LOCAL_USER` with `NV_ERR_NOT_SUPPORTED`. At device open the
driver queries `NV2080_CTRL_CMD_FB_GET_INFO_V2` for `IS_ZERO_FB`, with
`RAM_LOCATION == SYS_SHARED` as a fallback. `COHERENCE_INFO` is recorded for
logging. The current R620 kernel module hardcodes `RAM_LOCATION` to
`GPU_DEDICATED`, so the zero-FB index is the effective signal.

On a unified-memory device, allocations that keep `RM_MEMORY_KIND_LOCAL`
placement use class `NV01_MEMORY_SYSTEM` with a client owner and image/DMA
type. Block-linear image allocations use `LOCATION_PCI`, `PAGE_SIZE_BIG`,
`DEPTH_UNKNOWN`, `FORMAT_BLOCK_LINEAR`, `PHYSICALITY_CONTIGUOUS`,
`IGNORE_BANK_PLACEMENT` and `MAP_NOT_REQUIRED`; image allocations also set
`attr2` ZBC/GPU-cacheable, and `PERSISTENT_VIDMEM` is omitted. Linear images,
scratch and USERD use system-class allocations with 4 KiB pages. The semantic local kind is preserved so direct NVDEC decode, local
presentation planning, modifiers and split-plane policy stay unchanged.
System-backed mappings enable cache snooping, and block-linear NVKMS exports
set `genericMemory`. A unified-device block-linear DMA-BUF imported as system
memory is treated as local placement for direct decode.

This path is implemented and covered by the mock RM-layer tests, but it has
not been run on zero-FB hardware. In particular, the GB100/GB10x/GB20Y
decoder classes still have no verified profile; a DGX Spark-class device needs
a live class/engine trace and codec verification before advertising decode
profiles.

## GTX 1060 6GB hardware results

Fedora 45, proprietary 580.196.11, PCI 10de:1c03, GP106 architecture
0x130 implementation 6 revision 0xa1. RM reported 105 classes, nine
engines and NVDEC0 (0x13) with capBits `0100000002000000`.

* VDPAU allocated C06F and C2B0. The channel allocation had a null
  hUserdMemory[0], 64 ring entries and engine 0x13 at offset 0x80.
  After BIND and GPFIFO_SCHEDULE, RM_MAP_MEMORY on the subdevice mapped
  0x200 bytes of the channel itself. The CPU mapping cookie had a 0x200
  page offset. Keep the offset when computing the GPPut address.
* Direct channel initialization passed both the host and C2B0 semaphore
  tests. The first captured host packet used release word 0x01100002
  (4-byte release with WFI disabled). This differs from the separate
  callback below. The polling test did not require a non-stall interrupt.
* The X11 vendor trace batch captured pushbuffers and picture setups for
  12 inputs across MPEG-2, MPEG-4 Part 2, H.264, HEVC, VC-1 and 8-bit
  VP9. A separate [MPEG-1 client](mpeg1-nvdec.md#reference-and-results) captured all 36 MPEG-1 pictures. Direct submission has been verified for MPEG-1, MPEG-2, [MPEG-4 Part 2](mpeg4-nvdec.md#pascal-and-blackwell-traces), [H.264](h264-nvdec.md#pascal-and-blackwell-traces), [HEVC](hevc-nvdec.md#pascal-and-blackwell-traces), [VC-1](vc1-nvdec.md#pascal-and-blackwell-traces) and [8-bit VP9](vp9-nvdec.md#pascal-and-blackwell-traces). The tracer used its ring-change fallback on this host.
* After enabling NVIDIA DRM modesetting, rebuilding the initramfs and
  rebooting, GET_DEV_INFO reported supports_alloc=1, generic page kind
  0xfe, generation 0 and sector layout 1. The two-GOB modifier was
  `0x03000000004fe011`. The [R580 DRM driver](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/580.196.11/kernel-open/nvidia-drm/nvidia-drm-drv.c)
  had reported supports_alloc=0 before the rebuild.
* Synthetic VRAM PRIME export succeeded for all eight tested formats.
  EGL advertised and imported NV12, P010, P012, NV16 and P210 as external
  images. P016, YUV444 and S416 were unadvertised and returned EGL_BAD_MATCH.
  This probe checks import only. The MPEG-2 tests below check actual pixels.

## NVIDIA decode with Intel EGL (former compatibility mode)

The removed compatibility tester had an opt-in `--interop RENDER_NODE` mode
for the two 640×360 MPEG-2 streams on GP106 with 580.196.11. It required the
C06F/C2B0 profile, class C1B5 and COPY0, matched the requested node to an EGL
device and printed its GL renderer. On Intel HD Graphics 4600, Mesa advertised
linear NV12 and two Intel modifiers. A direct import of the GTX 1060
reconstruction with NVIDIA modifier `0x03000000004fe011` failed; that did not
establish whether Intel could access the underlying VRAM independently of the
layout.

1. NVDEC wrote block-linear NV12 in VRAM. All decoder references stayed there.
2. A second C06F FIFO shared the decoder GPU address space. Its [Pascal copy
   engine](../open-gpu-doc/classes/dma-copy/clc1b5.h) read two-GOB-high blocks
   and wrote pitched system memory. Both planes had 640-byte pitch. UV began at
   byte `0x3c000` (row 384), on a block boundary. One 640-byte × 564-row launch
   covered padded luma and 180 chroma rows.
3. The tester exported that RM allocation once through NVKMS and PRIME. Intel
   imported the same fd for both planes with offsets 0 and `0x3c000` and
   `DRM_FORMAT_MOD_LINEAR` on each. Neither video buffer was CPU mapped.
4. The host waited for NVDEC completion before copying in display order and
   for a flushed copy-engine semaphore before drawing. Intel GLES compared the
   image with an independently imported reference in an offscreen pbuffer.
   Reading the comparison result completed sampling before reuse. An
   asynchronous client would need to signal when it had finished with each
   output buffer. The test did not rely on implicit DMA-BUF fences.

Both streams passed on the HD 4600 with 36 copies and one video import each.
All 72 rendered frames matched VDPAU with zero RGB delta, including 23 B
pictures. The comparison measured rendered colors. The VA-API driver now
handles cross-GPU and linear presentation through the copy engine described
in [the VA design](va-api-design.md#device-memory-and-channels).

## MPEG-2 on Kepler

The GTX 760 (GK104, PCI `10de:1187`) passed both progressive 640×360
fixtures on Fedora 45, Linux `7.3.8-300.fc45.x86_64`, R470.256.02.
The [trace analysis](rm-tracer.md#gtx-760-trace-on-r470) describes
the vendor commands. The [direct implementation](../src/va/nvdec/mpeg2_mspdec.c)
uses the existing [TS parser](../tests/mpeg2_ts.c) and
[reference and display-order logic](../src/va/nvdec/mpeg2_nvdec.c).

| Fixture | I / P / B | NV12 frames identical to VDPAU | Peak absolute sample difference vs software FFmpeg |
|---|---|---:|---:|
| `mpeg2-ip.ts` | 3 / 33 / 0 | 36 / 36 | 5 |
| `mpeg2-ipb.ts` | 4 / 9 / 23 | 36 / 36 | 4 |

[H.264 on Kepler](h264-nvdec.md#kepler-on-r470) uses the same
[channel pair, workspace and surface comparison](../src/va/nvdec/mspdec.c)
with codec-specific setup buffers and reference slots. The
[MPEG-4 Part 2](mpeg4-nvdec.md#kepler-on-r470) and
[VC-1](vc1-nvdec.md#kepler-on-r470) paths use the same workspace and
readback comparison; both mirror the compact split-engine descriptors from
the GTX 760 trace and still need a hardware run.

The VDPAU files were generated on an earlier test machine. FFmpeg CUDA
hardware downloads on the GTX 760 matched both files byte for byte.
The default software comparison allows five levels per NV12 sample.
`--vdpau-reference` requires exact equality.

1. Require GK104, R470, FIFO A06F, MSVLD 95B1 on BSP (0x13) and MSPDEC
   95B2 on VP (0x1e). Create two channels in one RM client and GPU address
   space. Each has its own push buffer, notifier, USERD mapping and fence.
   R470 uses a 40-byte allocation envelope, a 56-byte DMA map and a
   two-byte schedule control. The channel allocation prefix matches R580
   through `engineType` at 0x80. RM infers the allocation length.
2. Use one coherent system memory mapping for the work buffers and three
   surfaces. Submit MSVLD on subchannel 4 with the picture header at 0x600,
   stream parameters at 0x704, slice data at 0x708 and intermediate ring at
   0x608. The slice table follows the stream parameters at byte offset 0x80.
   Addresses in the picture methods use 256-byte units.
3. Wait for MSVLD, then submit MSPDEC with the 0xe4-byte setup at 0x710.
   Bind the same intermediate parameters and ring at 0x714 and 0x718.
   Methods 0x72c, 0x730 and 0x734 select destination, forward and backward
   surfaces respectively. The engines share a communication area across
   pictures. No MSPPP channel is required for these fixtures.
4. For each stage, set the semaphore address and value at 0x240 and issue
   0x300 with value 1. In the serial implementation, using 3 from the
   vendor's longer submission sequence signalled before reconstruction
   finished. On a sampled P-picture the lower rows were still zero at
   that point. Using `EXECUTE=1` for both stages resolved the mismatch.
   The exact semantics of the remaining firmware control bits are unknown.
5. The verification loop reads each plane as two fields of row-major
   16×16-byte tiles. Y starts at 0 and UV at 0x3c000. The odd lines start
   0x1e000 and 0xf000 bytes after their respective plane bases. For byte
   column `x` and plane row `y`, add
   `(y / 32) * 16 * 640 + (x / 16) * 256 + ((y / 2) % 16) * 16 + x % 16`
   to the selected field base using integer division. This checks all
   visible samples without changing the reference surfaces. It establishes
   no DMA-BUF modifier or EGL compatibility.

## MPEG-2 on Pascal and Blackwell

The VDPAU archives listed the two streams in opposite orders. Matching by
filename and picture index gave 19 captured submissions per stream on
each GPU. All 38 pairs had identical NVDEC method sequences and identical
344-byte [picture setup](../open-gpu-doc/classes/video/nvdec_drv.h) dumps.
The tracer sizes those dumps using the local MPEG-2 struct. This establishes
compatibility for these streams without assuming a firmware ABI for other
codecs or features.

| VDPAU command | GP106 / 580.196.11 | GB205 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog / MPEG-2 control | 1 / 0x0fffffff / 0x20d1 | Same |
| Host acquire header | `0x20048004` | `0x20058017` |
| Acquire payload in word order | VA high, VA low, previous index, `0x1001` | VA low, VA high, previous index, zero, `0x1000` |
| Picture packet including acquire | 41 words | 42 words |
| NVDEC slot / completion releases | 1 / 0x101 | Same |
| Native NV12 modifier for both planes | `0x03000000004fe011` | `0x0300000000606011` |

VDPAU used host subchannel 4. The serial compatibility decoder used the
common completion fence described above. The direct MPEG-2 picture packet was
30 words on either GPU, including the six-word release. No Pascal-specific
picture packing was needed; the current VA backends use asynchronous fences.

The full runs used 640×360 moving TS fixtures and three VRAM surfaces per
stream. The same allocations back prediction and native NV12 EGL imports.
R580 returned `NV_ERR_NOT_SUPPORTED` (0x56) from
`NV_ESC_EXPORT_TO_DMABUF_FD` for the linear system-memory **reference**.
Both GPUs accepted the NVKMS/PRIME route with pitch layout for that
reference and block-linear layout for the decoded images.

FFmpeg VDPAU downloads on the 1060 matched the 5070 reference files by
SHA-256. With `--vdpau-reference` the EGL shader found zero differing
RGB pixels in display order on both machines. The I/P stream contained
3 I and 33 P pictures. The reordered stream contained 4 I, 9 P and 23 B
pictures. This compares rendered RGB, including the final delayed anchor.
The decoded allocation stays in VRAM.

## Driver ABI on x86-64

The [ABI probe](../tests/rm_abi.c) was compiled independently against
63 NVIDIA release tags from R580 through R620. Two representative branches are shown below.
The following sizes and offsets are bytes.

| Item | R580 | R615 | Consequence |
|---|---:|---:|---|
| NVOS64 allocation envelope / status offset | 48 / 40 | 48 / 40 | Same allocation ioctl envelope |
| NVOS54 control / NVOS46 DMA map | 32 / 64 | 32 / 64 | Same outer sizes |
| Device / subdevice allocation | 56 / 4 | 56 / 4 | Reuse initial discovery |
| GPU name control 0x20800110 | 132 | 68 | R580 has a Unicode union member, ASCII starts at byte 4 in both |
| Class list V2 / engines V2 | 804 / 340 | 804 / 340 | Query, retain existing legacy fallbacks |
| NVDEC caps V2 / decoder allocation | 12 / 12 | 12 / 12 | R580 calls these BSP, caps V2 command remains 0x801c02 |
| NV_MEMORY_ALLOCATION_PARAMS | 128 | 128 | Size and alignment fields at 0x40 and 0x48 in both |
| NV_CHANNEL_ALLOC_PARAMS | 0x170 | 0x178 | One initializer with two typed wire layouts |
| gpFifoOffset / gpFifoEntries | 0x08 / 0x10 | 0x08 / 0x10 | Ring discovery unchanged |
| hUserdMemory[0] | 0x20 | 0x24 | Handle moves four bytes |
| userdOffset[0] | 0x40 | 0x48 | Aligned 64-bit field moves eight bytes |
| engineType | 0x80 | 0x88 | Wrong layout can select the wrong engine |
| DRM GET_DEV_INFO / NVKMS private import | 36 / 28 | 36 / 28 | Still query actual page kind, generation, sector layout and allocation support |

NVIDIA added `hHandleVASpace` in [610.43.02](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/610.43.02/src/common/sdk/nvidia/inc/alloc/alloc_channel.h#L306-L320)
([commit 57130a27](https://github.com/NVIDIA/open-gpu-kernel-modules/commit/57130a2702d565be81200ea2e114abcb0455e8bb)).
All R595 tags checked, including [595.112.13](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/595.112.13/src/common/sdk/nvidia/inc/alloc/alloc_channel.h#L306-L320),
still use the earlier layout. The extra handle shifts USERD fields and
introduces padding. Passing a shorter size cannot correct those offsets.

| Branches | Tags checked | GPU name bytes | Channel bytes | Reported channel ABI |
|---|---:|---:|---:|---|
| R580, R590 | 30 | 0x84 | 0x170 | R580 |
| R595 | 23 | 0x44 | 0x170 | R580 |
| R610, R615, R620 | 10 | 0x44 | 0x178 | R610 |

The [ASCII-only GPU name layout](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/595.44.02/src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080gpu.h#L312-L326)
is already present in 595.44.02. Keep this decision independent of channel
allocation. These checks establish header compatibility. Live test results
are recorded separately under [Tested GPUs](#tested-gpus).

### DMA mapping before R580

The ABI probe also covered all 168 local release tags from 515.43.04
through 575.64.05. Each uses a 56-byte [NVOS46_PARAMETERS](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/575.64.05/src/common/sdk/nvidia/inc/nvos.h#L2133-L2147)
for `NV_ESC_RM_MAP_MEMORY_DMA` (0x57). All 168 handlers check the exact
request size and [reject mismatches](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/575.64.05/src/nvidia/arch/nvalloc/unix/src/escape.c#L619-L631).
[580.65.06](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/580.65.06/src/common/sdk/nvidia/inc/nvos.h#L2167-L2183)
added `flags2` and `kindOverride`. This moved `dmaOffset` from 0x28 to
0x30 and `status` from 0x30 to 0x38. [rm_map_memory_dma](../src/va/rm/transport.c)
sends 56 bytes on R470 and 64 bytes on the supported modern branches. The [tracer](../src/trace/rm_layout.h) reads both DMA
layouts by ioctl size. R515 through R575 remain inventory-only.

| Branches | DMA map bytes | Channel bytes | Memory allocation bytes | DRM GET_DEV_INFO bytes |
|---|---:|---:|---:|---:|
| R515, R520, R525, R530 | 56 | 0x130 | 120 | 20 |
| R535 | 56 | 0x130 or 0x168 | 120 | 20 |
| R545 | 56 | 0x168 | 128 | 28 or 32 |
| R550, R555, R560, R565 | 56 | 0x168 | 128 | 32 |
| R570 | 56 | 0x170 | 128 | 32 |
| R575 | 56 | 0x170 | 128 | 36 |
| R580 | 64 | 0x170 | 128 | 36 |

R575 is the closest candidate for a backport. Besides DMA mapping,
the probe found a smaller class-list V2 control (404 versus 804 bytes).
[profile.c](../src/va/rm/profile.c) already retries the legacy class-list query.
Verify that fallback on hardware before enabling the branch. R570 also
predates the inserted `mig_device` field in DRM GET_DEV_INFO, which shifts
the fields used to construct DMA-BUF modifiers.

## Hardware evidence from R580 VDPAU

I inspected libvdpau_nvidia.so.580.196.11 extracted from NVIDIA's
[Linux x86-64 no-compat32 package](https://download.nvidia.com/XFree86/Linux-x86_64/580.196.11/).
The package SHA-256 matched the published value
`cb77267538bfc7823ff14fb1a7834a91e541d8568c93b2ab7ead63f8f7ddea5d`.
Addresses below are ELF disassembly addresses before relocation.

* At 0x422e1 the library supplies the decoder preference table at 0x6ebe0
  to 0x2b780. The latter returns the first entry present in the supplied
  class list. [The table](../src/trace/nvdec_classes.h) includes C3B0, C2B0,
  C1B0, B6B0, B0B0 and A0B0 after C4B0. The local 615.78.08 table at
  0x6d6c0 ends at C4B0. Numeric sorting would also misplace B8B0.
  The live GTX 1060 inventory and allocation trace agreed on C2B0.
* The FIFO list includes **PASCAL_CHANNEL_GPFIFO_A (C06F)** at 0x373e2.
  At 0x3583e, C06F selects the callbacks at 0x358b0. Its submit routine
  at 0x34900 writes USERD GPPut at +0x8c for each mapping and returns.
  The newer path at 0x34940 also stores a token at USERMODE +0x90.
  The C06F dispatch clears the low flag bits. The USERMODE and token
  paths check a flag at 0x37510 and 0x36dff respectively. Do not require
  C661 or issue the C36F token controls on the C06F path.
* The C06F fence callback at 0x35310 emits the following host sequence.
  [NVIDIA's Pascal host class](../open-gpu-doc/classes/host/clc06f.h#L75)
  defines these methods. The current CA6F host release starts at 0x5c
  with the low address first.

| R580 C06F words | Meaning |
|---|---|
| `0x20040004` | Incrementing packet, host subchannel 0, four words starting at SEMAPHOREA 0x10 |
| `address >> 32`, `address & 0xffffffff`, `value` | Upper address, lower address and payload |
| `0x01000002` | SEMAPHORED RELEASE with 4-byte release size |
| `0x20010008`, `0` | NON_STALL_INTERRUPT at 0x20, handle zero. Whether required for polling is unknown |

Both have an 8-byte GPFIFO entry and GPPut at 0x8c. Preserve ordering of
command writes, ring writes and GPPut. The GP106 test confirmed the common context DMA, error notifier, VA and bind/schedule sequence. A matching FIFO class says
nothing about the decoder's firmware descriptor layout.

### Predicted VDPAU profiles from the former compatibility report

The removed compatibility report modelled `libvdpau_nvidia.so` 615.78.08's
VDPAU mask at `GPU+0x60` using NVDEC0 capability bytes. It required a known
decoder class and architecture 0x160 or later; older GPUs such as Pascal use a
different VDPAU path. The library also checks a second mask at `GPU+0x1c`
whose source is unknown. A masked profile has its bit cleared, while a missing
entry has no bit in the recovered table. These predictions never gated the
driver's decode tests.

| ID | VDPAU profile | Mask bit | Level | Max MBs | Max width/height |
|---:|---|---:|---:|---:|---:|
| 0 | MPEG1 | `0x00004` | 0 | 65536 | 4096 |
| 1 | MPEG2_SIMPLE | `0x00008` | 3 | 65536 | 4096 |
| 2 | MPEG2_MAIN | `0x00008` | 3 | 65536 | 4096 |
| 6 | H264_BASELINE | `0x00001` | 51 | 65536 | 4096 |
| 7 | H264_MAIN | `0x00001` | 51 | 65536 | 4096 |
| 8 | H264_HIGH | `0x00001` | 51 | 65536 | 4096 |
| 9 | VC1_SIMPLE | `0x00010` | 1 | 8190 | 2048 |
| 10 | VC1_MAIN | `0x00020` | 2 | 8190 | 2048 |
| 11 | VC1_ADVANCED | `0x00040` | 4 | 8190 | 2048 |
| 12 | MPEG4_PART2_SP | `0x00080` | 3 | 8192 | 2048 |
| 13 | MPEG4_PART2_ASP | `0x00080` | 5 | 8192 | 2048 |
| 14–17 | DIVX4_QMOBILE, MOBILE, HOME_THEATER, HD_1080P | `0x00100` | 0 | 8192 | 2048 |
| 18–21 | DIVX5_QMOBILE, MOBILE, HOME_THEATER, HD_1080P | `0x00200` | 0 | 8192 | 2048 |
| 22 | H264_CONSTRAINED_BASELINE | `0x00001` | 51 | 65536 | 4096 |
| 23 | H264_EXTENDED | `0x00001` | 51 | 65536 | 4096 |
| 24 | H264_PROGRESSIVE_HIGH | `0x00001` | 51 | 65536 | 4096 |
| 25 | H264_CONSTRAINED_HIGH | `0x00001` | 51 | 65536 | 4096 |
| 26 | H264_HIGH_444_PREDICTIVE | `0x00001` | 51 | 65536 | 4096 |
| 27 | VP9_PROFILE_0 | `0x00800` | 1 | 262144 | 8192 |
| 28 | VP9_PROFILE_1 | no entry | — | — | — |
| 29 | VP9_PROFILE_2 | `0x08000` | 1 | 262144 | 8192 |
| 30 | VP9_PROFILE_3 | no entry | — | — | — |
| 100 | HEVC_MAIN | `0x01000` | 153 | 262144 | 8192 |
| 101 | HEVC_MAIN_10 | `0x01000` | 153 | 262144 | 8192 |
| 102 | HEVC_MAIN_STILL | no entry | — | — | — |
| 103 | HEVC_MAIN_12 | `0x04000` | 153 | 262144 | 8192 |
| 104 | HEVC_MAIN_444 | `0x02000` | 153 | 262144 | 8192 |
| 105 | HEVC_MAIN_444_10 | `0x02000` | 153 | 262144 | 8192 |
| 106 | HEVC_MAIN_444_12 | `0x02000` | 153 | 262144 | 8192 |
| 107 | AV1_MAIN | `0x10000` | 16 | 262144 | 8192 |
| 108 | AV1_HIGH | no entry | — | — | — |
| 109 | AV1_PROFESSIONAL | no entry | — | — | — |

The model started with mask `0xffd`, cleared bit 0 when H.264 was disabled,
set bits `0x7000` when HEVC was enabled, set bit `0x8000` when VP9 high bit
depth was supported, and set bit `0x10000` for AV1 Main on architectures newer
than GA100.

Host-semaphore acquires must set `SEMAPHORED_ACQUIRE_SWITCH` on C06F and
`SEM_EXECUTE_ACQUIRE_SWITCH_TSG` on CA6F/C46F; vendor packets use
`0x1001` and `0x1000` respectively. Channel allocation must also set the
`NVOS04_FLAGS_CHANNEL_PBDMA_ACQUIRE_TIMEOUT` flags bit (bit 27 in
`NV_CHANNEL_ALLOC_PARAMS.flags`, present at the same offset in the R470/R580
layout). Without the timeout, a failed acquire never raises the robust-channel
error and stopping a blocked Kepler video channel left later channel
scheduling returning `NV_ERR_BUSY_RETRY` until reboot.

## Profile selection

The driver uses the loaded version's leading number to select the
[channel allocation ABI](../src/va/rm/channel.c) and [tracer ABI](../src/trace/rm_channel_580.h)
from the table above or the separate R470 path. Other branches remain
inventory-only for direct submission; the tracer can still capture another
client's calls.

### Engine selection at startup

[RM discovery](../src/va/rm/profile.c) reads the device class list for
[FIFO and USERMODE selection](../src/va/rm/backend.c). It enumerates the
engines and queries `NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST` for each one.
Architecture and implementation IDs appear in debug logs only.

The [backend class tables](../src/va/nvdec/classes.c) give the preference
order for decoder and copy classes independently. For each class the driver
chooses the lowest matching instance. The selected decoder instance supplies
both the NVDEC capability bytes and the engine allocation parameter. A failed
engine class query leaves that engine unavailable. Copy is optional.

Engine type `0x13` is both BSP and NVDEC0. Class `95B1` requires a separate
VP engine with `95B2`. The VA backend also needs PPP with `90B3` for display.
The following bindings were observed with `rmtrace-info` and the driver.

| GPU | Driver | FIFO | Decode | Reconstruction | Presentation | Copy |
|---|---|---|---|---|---|---|
| GTX 760 | 470.256.02 | A06F | BSP 95B1 | VP 95B2 | PPP 90B3 | COPY1 A0B5 |
| GTX 1060 | 470.256.02 | C06F | NVDEC0 C2B0 | — | — | COPY0 C1B5 |
| RTX 5070 | 620.85.02 | CA6F | NVDEC0 CFB0 | — | — | COPY0 CAB5 |

To add a class, verify its methods and descriptor against a trace and extend
the corresponding table. Exercise mixed class sets in `tests/rm_layers.c`
and check the displayed pixels on hardware before claiming codec coverage.

See [decoder capability bits and surface limits](nvdec-capabilities.md) for the
CUVID and VDPAU size calculations and their differences across classes.

### VA-API profile coverage

The direct VA-API driver selects decoder profiles from the advertised RM
classes and engines. The table separates hardware runs from profiles inferred
from NVIDIA headers.

| Generation | Decoder class | Channel / user mode | Status |
|---|---|---|---|
| Fermi GF10x | `A0B0` | None selected | No profile. Headers provide only the decoder class ID and disable GF100 support. |
| Kepler GK104 | `95B1` + `95B2` | `A06F` | Verified on GTX 760 with R470. `A0B5` copy class and advertised copy engine selected; local/system and padded block-linear round-trip copies verified. |
| Other Kepler | `B0B0` (unconfirmed) | `B06F`? | No profile; no method definitions or trace mapping the decoder class. |
| Maxwell | `B0B0` / `B6B0` | `B06F` | No profile. Headers provide decoder IDs and the `NVDEC2` descriptor note, but no method header. |
| Pascal GP100 / GP10B | `C1B0` | `C06F` | Header-derived profile. Derived surface formats unverified on hardware. |
| Pascal GP10x | `C2B0` | `C06F` | Verified on GTX 1060 with R580 and `C1B5`, including cross-GPU block-linear system-memory presentation to GTX 760 on R470. |
| Volta GV100 / TV100 | `C3B0` | `C36F` / `C361` | Header-derived profile. Derived surface formats unverified on hardware. |
| Turing TU10x / TU11x | `C4B0` | `C46F` / `C361` | Header-derived profile. Derived surface formats unverified on hardware. |
| Ampere GA100 | `C6B0` | `C56F` / `C361` | Profile present; direct hardware run still needed. |
| Ampere GA10x | `C7B0` | `C56F` / `C361` | Verified on RTX 3090 and RTX 3060 Ti. |
| Ada AD10x | `C9B0` | `C56F` / `C361` | Verified on RTX 4080 SUPER. |
| Hopper GH100 | `B8B0` | `C86F` / `C661` | Profile present; Hopper channel operations added from headers, hardware run still needed. |
| Blackwell GB20x | `CFB0` | `CA6F` / `C661` | Verified on RTX 5070 and RTX 5080, with `CAB5` copy. |
| Blackwell GB100/GB10x/GB20Y | `CDB0` / `CEB0` / `D1B0` | `C96F` or `CA6F` | No profile. Classes appear in vendor GPU tables; decoder method differences are unverified. Unified-memory allocation support is present but untested on hardware. |
| Rubin GR10x | `D2B0` | `C96F` | No profile. Class ID is present, but no method header or hardware evidence exists. |
| Tegra194 | `C5B0` | Tegra display stack | Outside the desktop PCI profile. |

The header-derived profiles use the existing `C9B0` method offsets shared by
all implemented base NVDEC methods. Surface selection now follows each
codec's resolved chroma and depth limits. In particular, C3B0 and C4B0
can expose P010 and P012, and C4B0 can expose HEVC 4:4:4. These are
predictions from class limits. Hardware verification is still pending.

### Copy engine capabilities

The driver queries the selected copy engine on the RM subdevice using
`CE_GET_CAPS_V2` with the legacy pointer query as a fallback. The input is
the engine type, including its instance. When neither control is available,
the driver retains the existing copy class behaviour. `rmtrace-info` prints
the raw table and flags for every copy engine.

| GPU | Driver | Copy instance and capability bytes |
|---|---|---|
| GTX 760 | 470.256.02 | COPY1 `60 03`, COPY2 `61 03` |
| GTX 1060 | 470.256.02 | COPY0/1 `e3 03`, COPY2/3 `e0 03` |
| RTX 5070 | 620.85.02 | COPY0 `e3 03`, COPY4 `e4 03`, COPY7 `ea 03` |

All reported non-pipelined block-linear transfers and system memory access.
The SYSMEM_READ and SYSMEM_WRITE flags describe performance preferences.
Component remapping depends on the methods implemented by the copy backend.

### Ampere RTX 3090 trace

[Issue #2](https://github.com/elFarto/nvdec-compat/issues/2) supplied 26
FFmpeg NVDEC captures on GA102, driver 620.70.10. The archive contains 415
picture setups. Each submitting RM client used C56F, C361 and C7B0.
Like CA6F, C56F uses a separate 512-byte USERD allocation, notification
index 3 and a work submission token. Allocate C361 with a null parameter
pointer. The initial host release uses the same method at `0x5c`.
CUVID binds NVDEC to subchannel 4. The former tester consistently bound and
submits on subchannel 2.

| Observation | RTX 3090 C7B0 | RTX 5070 CFB0 path |
|---|---|---|
| VP8 and AV1 addresses | One incrementing word in 256-byte units, reject addresses above 40 bits | Two non-incrementing words |
| HEVC, VP9 and AV1 scratch | Intra-top `0x4c8` only of the two optional bindings | Intra-top and `0x4dc` |
| HEVC `reserved6` | 0 | 9 |
| VP9 | Application 9 at all depths. Setup bytes `0x43`, `0xeb` and `0x108` clear | Host setup uses depth selectors and extension 6. Firmware parser also available |
| AV1 | `reserved12`, `reserved_stat` and byte `0x244` clear. Separate display planes only for grain | Retain tested extended setup and display bindings |

The scratch pattern held for all 158 AV1, 145 VP9 and 12 HEVC setups.
Fixture encoders and frame counts differ between the two archives. Compare
method bindings and stable fields rather than assuming byte-identical streams.
For H.264 the 3090 uses application 3, as in our direct implementation,
while the local Blackwell CUVID capture uses application 8. Retain the
existing direct H.264, MPEG-2, MPEG-4 and VC-1 submissions for testing.
Capture success alone says nothing about the direct decoder's output or
EGL import. Retest with `NVD_LOG=debug` and the `tests/check-va-*.sh` scripts,
checking for C56F/C7B0, token submission, per-fixture results and DMA-BUF
export.

### RTX 3090 direct retest and AV1 readback

The [516efa4 retest](https://github.com/elFarto/nvdec-compat/issues/2#issuecomment-7681884195)
passed all 15 non-AV1 fixtures (293 displayed frames), including native
VP9 at all three depths, and the synthetic DMA-BUF checks. All 11 AV1
fixtures completed submission but failed the CPU comparison.

The old AV1 checker read NV12 luma as 8-byte strips over eight rows and
chroma as 16-byte strips over eight rows. To reproduce the failure, pack
the 640×360 dav1d `av1-key.nv12` planes into zero-filled two-GOB-high
blocks using the four-row order of the former compatibility detiler.
Within each 64×8 GOB the byte offset for local coordinates x and y is
`(x / 32) * 256 + (y / 4) * 128 + ((x / 16) % 2) * 64 + (y % 4) * 16 + x % 16`
using integer division. Read it back using the old offset
`(x / strip) * 8 * strip + y * strip + x % strip`. This produces 44,473
luma and 20,658 chroma differences, exactly the reported 65,131 bytes
with maximum delta 241. This simulation supports a layout mismatch.
The trace contains no decoded VRAM dump.

The next checker imported the original VRAM through EGL using the runtime
modifier; the current VA-API backend exports through DMA-BUF instead. In the [3f298cc retest](https://github.com/elFarto/nvdec-compat/issues/2#issuecomment-7682362337)
all 191 AV1 displays and 48 additional grain-free comparisons matched
dav1d on the RTX 3090. The sole reported failure came from requiring a
chain of temporal segmentation updates. The generated stream had one
displayed temporal update and no chain. The suite now reports the chain
count separately and accepts a single update with matching pixels.

## Design and verification

1. **Driver transport.** Keep version and per-request layouts on the RM
   device. [transport.c](../src/va/rm/transport.c) selects the branch for every allocation.
   [device.c](../src/va/rm/device.c) reads card names from the proc interface. The [R580 channel layout](../src/trace/rm_channel_580.h) has static size and
   field assertions alongside the checks for modern headers in `channel.c`. Test R580 on a newer GPU as a control
   to isolate driver changes.
2. **Device inventory and submission.** [profile.c](../src/va/rm/profile.c)
   selects classes from the reported inventory and keeps execution permission
   separate. [channel.c](../src/va/rm/channel.c) takes the selected FIFO,
   USERMODE, engine and decoder. GB205 on 615.78.08 and 620.85.02 runs the codec suite. GP106 on
   580.196.11 runs MPEG-2, MPEG-4 Part 2, H.264, HEVC, VP9 Profile 0, VC-1 and synthetic DMA-BUF checks.
   Keep class-specific methods
   out of the driver version checks.
3. **Memory and display.** Test system memory mapping, then VRAM,
   then DRM export/import independently. Query DRM capabilities even when
   a class matches. Do not copy a Blackwell modifier, page kind or BAR1
   assumption onto Pascal. Keep DMA-BUF interoperability results distinct
   from host and NVDEC fence results.
4. **Decoder.** Bind the class actually advertised for the selected engine.
   Validate a decoder semaphore before submitting pictures. Keep codec
   capability, descriptor and layout selection outside RM. Do not reuse the
   Blackwell codec suite merely because a channel is working.

After `meson setup build`, run the CPU checks with `meson test -C build rm-layers`. Compare the header snapshots
without changing the active NVIDIA checkout as follows.

```sh
mkdir -p build/abi
for tag in 575.64.05 580.65.06 580.196.11 590.48.01 595.44.02 595.112.13 610.43.02 615.78.08 620.85.02; do
    dir=build/abi/$tag
    mkdir -p "$dir"
    git -C open-gpu-kernel-modules rev-parse --verify --quiet "refs/tags/$tag" >/dev/null ||
        git -C open-gpu-kernel-modules fetch --depth 1 origin tag "$tag"
    git -C open-gpu-kernel-modules archive "$tag" src/common/sdk/nvidia/inc \
        kernel-open/common/inc src/nvidia/arch/nvalloc/unix/include \
        src/common/unix/common/inc src/nvidia-modeset/kapi/interface \
        src/nvidia-modeset/interface kernel-open/nvidia-drm | tar -x -C "$dir"
    meson setup "$dir-build" -Dopen_gpu_kernel_modules="$dir"
    meson compile -C "$dir-build" rm-abi
    "$dir-build/rm-abi" > "$dir.txt"
done
diff -u build/abi/575.64.05.txt build/abi/580.65.06.txt
diff -u build/abi/590.48.01.txt build/abi/595.44.02.txt
diff -u build/abi/595.112.13.txt build/abi/610.43.02.txt
```

Build the app with the normal modern headers. The older checkout above is
only for the ABI probe. On a GTX 1060 the following command captures the vendor path.

```sh
meson compile -C build
./build/trace-vdpau -o gtx1060-r580.tar.gz samples/compat/mpeg2-ipb.ts samples/compat/h264-ip.h264
```

The [tracer](../src/trace/submission.c) now recognizes the older decoder
classes and selects USERD offsets from the declared channel parameter
size or, for unsized requests, the loaded driver branch. Compare
the reported candidate with the actual RM allocation under the channel.
Inspect CPU mappings if USERD is missing. A class-list match remains a
prediction until the allocation succeeds.

### Kepler stream segments

On GK104 with R470.256.02, method `0x704` points to a table of four
length words followed by four offset words. The stream base comes from
`0x708` in units of 256 bytes. The offsets used here are in bytes. The
[shared descriptor](../src/common/msvld_stream.h) uses slot 1 for one
contiguous input including the trailer, with all other words zero.
This interpretation covers the tested sizes and offsets. The meaning of
other bits and modes is unverified.

In issue 3's fourth trace, job 014, the first MPEG-2 picture has lengths
`[0, 0x4b9c, 0, 0x10]` and offsets `[0x400000, 0, 0x4b9c, 0x400000]`.
The NVIDIA driver maps **0x401000** bytes at `0x100940000`. The final
16-byte segment is therefore inside its mapping. All six captured Kepler
jobs map that extra page. The earlier implementation copied the trailer
immediately after the slices but still described it at +4 MiB.

With both targets allocated first, our workspace started at `0x1000f5000`.
Adding the stream offset `0x370000` and the erroneous final segment offset
`0x400000` gives `0x100865000`, exactly the exclusive end of the mapping
and the MSVLD read address in all three Xid 31 reports. A subsequent mapping
there could hide the fault. Adding backing memory also suppressed it, but
left the engine reading unrelated data.

With the original mapping size and slot 1 alone, both MPEG-2 fixtures
matched VDPAU. Moving the input by 4096 bytes and setting slot 1's offset
to 4096 also worked. Keep the slot index when packing the input. Using
slot 0 with offset word 1 in the first position produced incorrect pixels.
See the [early export regression test](va-api-design.md#ffmpeg-hardware-check).

### Kepler MPEG-2 workspace sizing

The [VA-API backend](../src/va/nvdec/mpeg2_mspdec.c) packs the firmware
buffers into one job-owned input mapping per picture. R470 uses multiple allocations, so
the distances between addresses in a capture include allocator padding.
The exception to watch for is the slice table at stream parameters +128
bytes. There is no independent method for its address.

In the x86-64 libnvcuvid.so.470.256.02 on the GTX 760 host, code at
`0x1cb73` rounds the number of macroblock rows up to an even number for
the two fields. Code at `0x1da3c` computes the intermediate ring size.
For coded dimensions in pixels the calculation is

```text
w = ceil(width / 16)
h = ceil(height / 16)
bucket_bytes = 3 * w * 256
ring_bytes = align_up(max(65536, 948 * w * align_up(h, 2) + 520 * h), 256)
```

MSVLD method `0x60c` takes bytes. MSPDEC setup offsets `0x24` and `0x28`
take bucket and ring sizes in 256-byte units. Neither depends on the
presentation pitch or the amount of spare space in a reused mapping.
For 640×360 the result is 120 bucket units and a `0xe1200` byte ring.
The [regression test](../tests/va_mpeg2.c) checks eight captures from
96×64 to 3840×2176, including the minimum ring size.

The MSVLD control word at `0x700` contains the low 12 bits of the slice
count in bits 4–15 and its next bit in bit 20 (code at `0x1f3c1`).
The high bit has only been tested in software. The meaning of MSVLD
bit 19 and MSPDEC bit 24 remains unknown. CUVID looks up an internal
surface slot and shifts it left by 26 for MSPDEC. This driver uses the
zero fallback and supplies the target and prediction addresses directly.
The effect of the slot on error handling is unverified.

## Tested GPUs

These configurations have direct decode reports. See the [codec coverage matrix](nvdec-codec-coverage.md) for the features tested.

| Architecture | GPU | Chip and Linux driver |
| --- | --- | --- |
| Blackwell | GeForce RTX 5070 | GB205 · `615.78.08`, `620.85.02` |
| Blackwell | GeForce RTX 5080 | GB203 · [`620.85.02`](https://github.com/elFarto/nvdec-compat/issues/6) |
| Ada Lovelace | GeForce RTX 4080 SUPER | AD103 · [`620.85.02`](https://github.com/elFarto/nvdec-compat/pull/5) |
| Ampere | GeForce RTX 3090 | GA102 · `620.70.10` |
| Ampere | GeForce RTX 3060 Ti | GA104 · [`620.85.02`](https://github.com/elFarto/nvdec-compat/issues/4) |
| Pascal | GeForce GTX 1060 | GP106 · `580.196.11` |
| Kepler | GeForce GTX 760 | GK104 · `470.256.02` |
