# Direct HEVC decode and EGL import

The former compatibility suite decoded a generated 640×360 progressive 8-bit
4:2:0 Main Annex B stream with an IDR followed by eleven single-slice P
pictures, one active past reference and no display reordering. The Linux
NVIDIA kernel driver submitted the pictures to NVDEC without CUVID or VDPAU.
The current VA-API coverage, including high depth, 4:2:2 and 4:4:4, is under
[VA-API driver](#va-api-driver). The compatibility executable has been
removed; its fixture remains in `build/tests/fixtures` for the VA checks.

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-hevc
```

`meson compile -C build vdpau-references` still generates the historical VDPAU reference
in `build/tests/fixtures/hevc-ip.vdpau.nv12`.

## Pascal and Blackwell traces

The VDPAU captures used identical input bytes. The following values apply to the 640×360 Main fixture. Select the HEVC layout by the decoder class allocated by the channel. The FIFO class determines host synchronization independently.

| VDPAU setting | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / control / execute | 7 / `0x2057` / `0x100` | Same |
| Host acquire including packet header | 5 words | 6 words |
| Picture including acquire and both NVDEC releases | 103 words | 108 words |
| Intra-top buffer `0x4c8` and unnamed method `0x4dc` | Absent | Both bound |
| `reserved6` at byte `0x71` | 0 | 9 |
| `v1.hevc_main10_444_ext.HevcFltAboveOffset` at `0xf0` | `0x1f28` | `0x1f95` |
| `v1.hevc_main10_444_ext.HevcSaoAboveOffset` at `0xf4` | `0x20ae` | `0x251c` |
| DRM modifier for both NV12 planes | `0x03000000004fe011` | `0x0300000000606011` |

The table records VDPAU placement. The direct decoder uses `0x1f95` and `0x251c` on both classes, in 256-byte units from the filter buffer. Using the larger layout on GP106 passed all 12 frames with zero differing RGB pixels. The required region sizes for other geometries remain unverified.

Across all 12 picture pairs, only those two fields and `reserved6` differed within the public `nvdec_hevc_pic_s` (size `0x114`). The tracer captured a 4096-byte region per picture. Byte `0x11c` outside the struct was zero on Pascal and six on Blackwell. Its purpose is unknown. The direct implementation leaves that byte zero on both GPUs.

For the command comparison, join split picture submissions across ring wrap and exclude independent host releases. The NVDEC method order matches on all 12 pictures after accounting for the two extra Blackwell bindings. VDPAU writes 17 luma and 17 chroma bases with UV at `+0x3c000` for every slot. The serial direct test binds four slots, requests NVDEC status and waits on a single completion fence.

## Submission and references

1. Open the selected C2B0 or CFB0 decode object and select HEVC application 7. Allocate mapped scratch for the NVIDIA picture descriptor, bitstream, scaling and tile tables, filter and SAO data, intra-top data, co-located motion data and status. The Blackwell HEVC trace also binds method `0x4dc` to writable scratch. The public class headers do not identify its purpose. [GPU initialization](gpu-initialization.md) [NVDEC method definitions](../open-gpu-doc/classes/video/clc9b0.h)
2. Populate `nvdec_hevc_pic_s` from the active SPS, PPS and slice. The bitstream holds a start code followed by the slice NAL. The single-tile geometry table contains the width and height in CTUs. The scratch stride and filter, SAO and bitstream-control offsets use the shared 640×360 layout above. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L353) [HEVC implementation](../src/va/nvdec/hevc_nvdec.c)
3. Resolve the negative short-term references by picture order count and retain the slots listed in the reference picture set. Populate the initial list and POC differences in the firmware descriptor. Bind luma and chroma VAs independently and use the same slot for the corresponding motion data. Wait for the NVDEC fence and check the decoded macroblock count and firmware error fields.
4. Use KBL, two GOBs per block, and the class-specific value in `reserved6` at byte `0x71` of the picture descriptor. Export the existing decode/reference VRAM as a PRIME DMA-BUF and import it as NV12 with the modifier reported for that device. Both planes have a 640-byte pitch, with Y at zero and UV at `0x3c000`. EGL completes its readback before the slot can be reused. [DRM export](../src/va/drm/dmabuf.c) [EGL comparison](../tests/va_mpeg2_egl.c)

## Verification

On both GPUs, all 12 frames in display order matched the native EGL rendering of the local VDPAU reference with zero differing RGB pixels. Both VDPAU NV12 downloads matched the FFmpeg software reference byte for byte. The fixture used three of the four allocated VRAM slots. The display path used the same allocations as decode and prediction.

## Blackwell layout experiment

On Blackwell with `reserved6=0` and the same geometry, native YUV EGL sampling showed mismatches. The raw-byte test with the four-row GOB address map matched FFmpeg at every visible sample. Restoring `9` made native EGL sampling match again. A byte dump of the first frame with `9` matched the entire visible FFmpeg reference when read with the progressive MPEG-2 map, with eight rows per group, 8-byte luma groups and 16-byte UV groups. This establishes that the undocumented byte affects the reconstruction's address layout for this configuration. The meaning of its individual bits remains unknown.

Reading the `reserved6=9` dump with the VP9 KBL viewer applies the inverse of the address permutation observed when EGL reads a four-row KBL surface. Composing the measured NV12 EGL luma and chroma permutations with the four-row KBL address map gave the progressive MPEG-2 address for every visible byte. The UV permutation is its own inverse, so the two wrong interpretations read identical chroma bytes on the paired HEVC captures. The Y permutation is not its own inverse, and the two interpretations differ at 48,432 visible luma bytes for that frame. [Measured EGL plane addressing](vp9-nvdec.md#separate-nv12-egl-plane-imports)

The implemented subset uses Annex B, single-slice IDR/P pictures, one active short-term past reference and no reordering. Main 10, B pictures, tiles, WPP, multiple slices and other dimensions need separate work.

## VA-API driver

HEVC NVDEC submission is asynchronous. Its state tail tracks reference-picture
slot assignments and writer sequences until retirement, while each job owns
its input mapping and pins the auxiliary allocation containing filtering
scratch, intra-top, method `0x4dc` storage and co-located motion data. The
NVDEC channel executes queued jobs in order, so no host worker is required.
The RTX 5070 VA-API suite was rechecked with asynchronous submission enabled.

The VA-API frontend (`src/va/va/decode/hevc.c`) accepts the base and extension
`VAPictureParameterBufferHEVC` and `VASliceParameterBufferHEVC` layouts, IQ
matrices, and one or more slice-data buffers per picture. It builds the Annex B
byte stream, derives `sw_hdr_skip_length` and inline-RPS state from the VA
picture parameters, and pins the active short-term references. The NVDEC backend
(`src/va/nvdec/hevc_nvdec.c`) computes the picture setup and scratch geometry from
the surface pitch and coded dimensions, binds up to 17 picture slots and the
co-located motion buffer, and validates the firmware status before committing
reference state.

The scratch offsets match the CUVID 620.85.02 layout:

- `colMvBuffersize = ceil(width/64) * ceil(height/64)` in 256-byte units.
- With `R = ceil(height/32)` and the byte pitch `P`,
  `HevcSaoBufferOffset = 76R`, `HevcBsdCtrlOffset = 684R`,
  `HevcFltAboveOffset = 703R`, `HevcSaoAboveOffset = R * (705 + P/8)`,
  the intra-top offset is `HevcSaoAboveOffset + R * (P/16)`, and the unnamed
  `0x4dc` buffer follows 64 KiB later.
- `framestride` is the luma pitch in samples, not bytes. For 8-bit 4:2:0 it
  equals `P`; for P010/P012 the pitch is twice the sample count.
- CUVID writes two setup words beyond the public `nvdec_hevc_pic_s`: at `0x11c`
  it stores `framestride / 128 + 1`, and at `0x120` it stores `0xffff`. The
  former compatibility decoder left these zero and passed the 640×360 fixture,
  but the VA-API backend failed 1024×360 and 1920×1080 inter pictures with firmware
  error status 11 until it wrote the same words.
- `reserved6` is `2` for P010/P012 and P210/P212 on Blackwell, and `9` for
  8-bit NV12/NV16; the reserved 16-bit word at `0xba` (`reserved7`) is `0`, `3`
  and `6` for 8/10/12-bit 4:2:0 and `1`, `4` and `7` for 8/10/12-bit 4:2:2 in
  CUVID traces. Setting these values was required for correct high-bit-depth
  inter prediction. The 4:2:2 scratch offsets match the 4:2:0 formulas for the
  tested 640×360 10/12-bit streams; chroma planes retain the full coded height.
- Scaling matrices are placed in a 1008-byte hardware block: 8 bytes of
  16×16/32×32 DC values, 8 reserved bytes, then the 4×4, 8×8, 16×16 and 32×32
  matrices in VA buffer order. The slice edge offset (`v3.HevcSliceEdgeOffset`)
  equals `HevcSaoAboveOffset`, matching CUVID.

The frontend parses the first slice header to recover the short-term RPS
index or inline size and any long-term RPS syntax; VA supplies no bit count
for the latter. This sets `sw_hdr_skip_length` and
`num_bits_short_term_ref_pics_in_slice` to the same values seen in CUVID
traces. HEVC field pictures are accepted when `CurrPic` and reference entries
carry consistent `VA_PICTURE_HEVC_FIELD_PIC`/`BOTTOM_FIELD` flags. Unavailable
client placeholders without an RPS flag are skipped, while decoded DPB
pictures that are not used by the current picture are retained so a later RPS
can reuse their slots. The initial firmware candidate lists follow
`RefPicSetStCurrBefore` (descending POC), `RefPicSetStCurrAfter` (ascending
POC) and `RefPicSetLtCurr` order; slice list modifications are parsed by the
firmware. Retained unreferenced DPB pictures stay bound and long-term slots
set `longtermflag`, while `num_ref_frames` counts the active RPS references.
Tiles use the row-major list of `(column width, row height)` CTU pairs from
`column_width_minus1[]`/`row_height_minus1[]`, up to 20 columns by 22 rows.
The firmware scaling block stores each matrix transposed relative to the VA
IQ buffer. Because VA has no `deblocking_filter_control_present_flag`, the
frontend enables it when the override/disable flags or beta/tc offsets are
nonzero, matching CUVID captures.

`VAProfileHEVCMain`, `VAProfileHEVCMain10` and `VAProfileHEVCMain12` are
advertised when the hardware reports 4:2:0 support, the required NV12/P010/P012
surface formats exist, and the measured capability depth permits them.
`VAProfileHEVCMain422_10` and `VAProfileHEVCMain422_12` are additionally
advertised on the Blackwell profile when P208/NV16, P210 and P212 surface
formats are available. `VAProfileHEVCMain444`, `VAProfileHEVCMain444_10` and
`VAProfileHEVCMain444_12` require the HEVC 4:4:4 capability and a surface
format at the profile depth. Planar output also requires a compatible copy
engine. C7B0 profile tests cover native NV24, P410 and P412 and
copy-dependent YUV444 and S416. Hardware verification of these paths
on C7B0 is still pending.

The VA surface names for 4:2:2 are semiplanar: P208/NV16 for 8 bit, P210 for
10 bit and P212 for 12 bit. libva does not define the P210/P212 VA FourCC
macros, so the driver carries guarded local definitions. Installed libdrm
headers may also omit `DRM_FORMAT_P212`; the local fallback matches
`nvidia-drm-format.h`. P212 uses the same 16-bit container and full-height
UV layout as P210 with 12 valid MSBs.

HEVC 4:4:4 surfaces are available in both planar and native semiplanar VA
formats. Planar `VA_FOURCC_444P` maps to `DRM_FORMAT_YUV444` (three R8 planes)
for 8 bit, and libva's 16-bit `VA_FOURCC_Q416` maps to `DRM_FORMAT_S416`
(three R16 planes, MSB-aligned 10/12-bit samples in 16-bit words) for the
high-depth profiles. Guarded local `VA_FOURCC_NV24`, `VA_FOURCC_P410` and
`VA_FOURCC_P412` definitions expose NVDEC's native two-plane layout directly:
luma plus interleaved UV in `DRM_FORMAT_NV24` for 8 bit and NVIDIA's guarded
`DRM_FORMAT_P410`/`P412` for 10/12 bit, with the interleaved chroma plane at
full width and its own stride.

NVDEC reconstructs 4:4:4 as two semiplanar planes. When a client requests
NV24/P410/P412 on the same GPU, decode, prediction references and the native
block-linear presentation allocation share the same storage, so the surface is
zero-copy decodable and exportable. For planar 444P/Q416 surfaces, or when a
semiplanar surface cannot be decoded directly (for example linear or
cross-GPU presentation), the backend keeps a private block-linear semiplanar
reconstruction and uses the copy engine to transfer same-format semiplanar
planes or split UV into planar U and V with component remap. The planar copy
path requires a linear destination; imported tiled planar 4:4:4 presentation
surfaces are refused. The frontend accepts planar or semiplanar 4:4:4 surfaces
as references and the backend checks that they share the same reconstruction
layout, so mixed planar/NV24/P410/P412 reference pools can stay zero-copy.
Descriptor traces set `reserved7` to 2, 5 and 8 for
8/10/12-bit 4:4:4 (the previous 4:2:2 formula plus one), `framestride[1]` to
the interleaved chroma stride in samples, and, for high-depth 4:4:4, size the
SAO/intra scratch stride as `1.5 * luma pitch + 8` bytes. S416 composed export
uses `DRM_FORMAT_S416` with three R16 layers in the separate-layer form;
NV24/P410/P412 composed exports use the native format and their separate-layer
forms use `R8`/`RG88` or `R16`/`RG1616` (or the GR variants for linear
NVIDIA/foreign consumers).

P012 surfaces are still advertised through surface attributes, but
`vaExportSurfaceHandle` describes them with the P016 FourCC and composed layer
format. P012 and P016 share the same 16-bit MSB-aligned two-plane layout, and
Firefox's VA-API importer rejects P012 while accepting P016. Firefox 162 on the
RTX 5070 kept Main, Main10 and Main12 clips on `hevc_nvdec`; five 640×360
frames per clip matched software playback within GPU/CPU conversion
differences (worst channel delta 14, PSNR at least 34 dB).

Verified on RTX 5070 (GB205), driver 620.85.02, decoder class CFB0: native EGL
comparisons matched FFmpeg software output for the 12-frame 640×360 fixture,
48-frame Main I/P/B with multiple references and weighted prediction, 398×258
cropped Main, 1024×576 Main, 640×360 with default scaling lists, 24-frame Main10
(P010), 12-frame Main12 (P012), 16-frame 8-bit Main 4:2:2 (P208), 24-frame
10-bit Main 4:2:2 (P210), 12-frame 12-bit Main 4:2:2 (P212), and 4-slice NVENC
Main. The 4:2:2 fixtures include B pictures and multiple references. These
tests cover B-picture reordering, multiple short-term references,
POC/difference mapping, scaling-list data, high bit depth, 4:2:2 full-height
chroma, wider geometry, and the range-extension buffer layout used by Main12.

The FFmpeg 8.1 VA-API surface format table has no P208/P210/P212 entries. The
hardware script therefore preloads a test-only probe that advertises the
corresponding 422H/Y210/Y212 names to FFmpeg and translates the requested
pixel-format attribute back to P208/P210/P212 at `vaCreateSurfaces`. The
exported descriptor and sampled P208/P210/P212 planes remain the driver's
native output. For 4:4:4 the probe similarly translates 444P/Q416 and
NV24/P410/P412 through FFmpeg-visible names. It compares 8-bit planar 444P
through separate R8 EGL imports; NV24/P410/P412 through both exact
`vaGetImage` readback and separate-layer EGL imports (`R8`+`RG88` or
`R16`+`RG1616`); and high-depth planar Q416 through exact `vaGetImage`
plane readback. The script skips its 4:2:2 fixtures when `vainfo` does not
report `VAProfileHEVCMain422_10`, and its 4:4:4 fixtures when
`VAProfileHEVCMain444` is absent; set `NV_TEST_HIGH_422=1` or
`NV_TEST_MAIN444=1` to force them. Native EGL does not advertise the combined
S416 format or planar YUV444 on all tested stacks. Firefox's VA-API surface
importer currently accepts only NV12, YV12, P010 and P016, so Firefox playback
does not import these 4:4:4 surfaces zero-copy; the 4:4:4 formats target
direct VA-API and EGL clients.

The same script verifies field-coded and less common coding tools against
FFmpeg software output using checksum-pinned FATE fixtures and generated
streams. All comparisons below matched exactly on RTX 5070 / 620.85.02:
`hevc/paired_fields.hevc` (four 1920×540 10-bit 4:2:2 fields alternating top
and bottom, P210), generated 16-frame top-first and bottom-first Main field
streams, `TILES_A_Cisco_2.bit` and `TILES_B_Cisco_1.bit` (100 1920×1080
pictures each with 5×5 non-uniform and uniform tile layouts and per-picture
tile changes), `WPP_A_ericsson_MAIN_2.bit` (48 pictures), `DSLICE_A_HHI_5.bit`
(50 pictures with dependent slice segments), `ipcm_A_NEC_3.bit` and
`IPCM_A_RExt_NEC.bit` (PCM), `TSKIP_A_MS_3.bit` (17 transform-skip pictures),
`CONFWIN_A_Sony_1.bit` (60 pictures with one-unit crop on all four sides,
compared against uncropped software output at the coded 416×240 size),
`QMATRIX_A_RExt_Sony_1.bit` (20 1280×720 8-bit 4:4:4 pictures with explicit
scaling lists and transform-skip syntax), `LTRPSPS_A_Qualcomm_1.bit` (500
pictures using SPS long-term references and list modifications),
`SAO_A_MediaTek_4.bit` (60), `STRUCT_A_Samsung_5.bit` (60),
`RQT_A_HHI_4.bit` (2), and `AMP_D_Hisilicon.bit` (100). Generated 64×64,
144×144, 8192×128 and 128×8192 streams also matched, covering both maximum
coded axes and frames below the reported 144-pixel minimum. The FATE
`PICSIZE_A_Bossen_1.bit` stream requires 1056×8440; the driver and FFmpeg
reject it before allocation because height exceeds the 8192 hardware and
client constraint. The combined 8192×8192 corner, maximum tile grids,
inter-picture resolution changes, VUI/SEI/HDR metadata propagation, SCC,
MV-HEVC and alpha decode remain open.

Verified on RTX 5070, driver 620.85.02: 24-frame 640×360 Main 4:4:4 8-bit
(444P and NV24) and 10-bit (Q416 and P410) streams with B pictures and
multiple references, 12-frame 12-bit (Q416 and P412) streams, and a 398×258
10-bit P410 stream matched FFmpeg software output exactly across all planes.
The NV24/P410/P412 runs used the native block-linear vendor modifier for the
zero-copy decode/presentation storage, imported as separate EGL layers and
also compared through exact `vaGetImage` readback. The 398×258 fixtures cover
both native P410 and planar Q416 output.

## GTX 1060 Main 10 and Main 12

C2B0 permits 12-bit HEVC 4:2:0. The driver derives P010 and P012 from
the active codec limits when resolving surface formats.
For linear presentation, the NVDEC planner permits the copy engine to
copy these semiplanar formats from private tiled reconstruction.

On GP106 with 580.196.11, `tests/check-va-hevc.sh` matched all 132 frames
on both the GTX 1060 (native tiled) and Intel HD 4600 (linear). Each run
included 24 P010 and 12 P012 frames. The linear EGL checker preserves
both bytes of each component through its RGBA8 framebuffer. The 4:2:2
and 4:4:4 fixtures were skipped.

On GP106 with 470.256.02 the Intel HD 4600 linear route matched all 124
frames, including the same 36 high-depth frames. The optional multi-slice
encoder was unavailable. Both NVIDIA importers (GTX 1060 and GTX 760)
matched 88 NV12 frames, but failed to import plane zero of P010 and P012
with `EGL_BAD_MATCH`. On both devices `egl-modifiers` listed P010 but
omitted R16, the separate luma plane format used by the checker. On the
same GTX 1060 with 470.256.02, the extended Main-conformance, field,
long-term-reference and 8192-axis fixtures also matched through both native
NVIDIA and linear Intel routes; 4:2:2 and 4:4:4 fixtures were skipped because
the 470 profile table does not advertise those profiles.

A separate probe on 470.256.02 passed both DMA-BUF plane offsets and
pitches to a single EGL image. Both the GTX 1060 (tiled) and GTX 760
(linear) imported composed P010 and sampled the first frame through
`samplerExternalOES` without GL errors. The probe did not check RGB
conversion accuracy. Both devices rejected composed P012 and P016 with
`EGL_BAD_MATCH`.

For the [four Firefox clips](va-playback.md#high-bit-depth-hevc-on-r470),
`vaGetImage` into P010 and P012 matched FFmpeg software output byte for
byte on each NVIDIA route (144 Main 10 and 132 Main 12 frames). P012
is the VA image format even though the DMA-BUF export uses P016.

## FFmpeg 8.1.4 surface negotiation

The stock FFmpeg playback path on RTX 5070 / 620.85.02 identified the
correct range extension profiles. The driver returned a codec-wide list
of formats from `vaQuerySurfaceAttributes`. FFmpeg skipped unknown FourCCs
and chose P010 for both 10-bit 4:2:2 and 10-bit 4:4:4. Those targets have
the wrong chroma geometry, so the HEVC frontend rejected the picture with
`VA_STATUS_ERROR_INVALID_SURFACE`. The 8-bit 4:4:4 control chose 444P and
passed. Filtering the list by configuration could prevent incompatible
choices but would not supply the missing client mappings.

In a [local FFmpeg 8.1.4 experiment](ffmpeg/README.md#va-api-playback), adding P208 → NV16, P210 → P210,
P212 → P212, P410 → P410 and P412 → P412 to the VA format tables in
`libavcodec/vaapi_decode.c` and `libavutil/hwcontext_vaapi.c` enabled
all five 4:2:2 and three high-depth 4:4:4 playback cases. With the test
probe's FourCC substitutions disabled, all 344 displayed frames matched
software exactly. This used the unchanged driver and a modified client.
