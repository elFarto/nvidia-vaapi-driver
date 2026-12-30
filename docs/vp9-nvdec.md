# Direct VP9 decode

The former compatibility suite decoded generated 640×360 VP9 Profile 0
fixtures into NV12 and moving 10-bit and 12-bit Profile 2 fixtures into P010
and P012 through the NVIDIA kernel driver. It built the descriptor,
probability table and tile record from the IVF input without saved pushbuffers,
VDPAU or captured probabilities. The compatibility executable has been
removed; the fixtures remain in `build/tests/fixtures` for the current VA checks.

```sh
meson setup --reconfigure build -Dtest_groups=regression
meson test -C build --suite regression-vp9
```

## Pascal and Blackwell traces

Use a working VDPAU display to generate the optional Profile 0 reference files.
`meson compile -C build vdpau-references` produces them for the historical comparisons
below. The current VA-API path uses libvpx references and native EGL sampling.

The same five 640×360 inputs produced 97 pairs of VDPAU picture submissions. The host acquire and the two Blackwell scratch bindings account for the command sequence differences after reassembling split ring entries. The host parser uses a single address word in 256-byte units for each binding on both GPUs. The firmware parser keeps its two-word address packets.

| VDPAU setting | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / control / execute | 9 / `0x12059` / `0x100` | Same |
| Intra-top `0x4c8` and unnamed `0x4dc` | Absent | Both bound |
| `reserved5` at byte `0xeb` | 0 | 9 |
| Setup byte `0x108` outside the 256-byte public struct | 0 | 6 |
| Native NV12 modifier for both planes | `0x03000000004fe011` | `0x0300000000606011` |

The other differences in the 512-byte setup dumps occurred at `mcomp_filter_type` (byte `0x79`, picture 13 of the moving, segmentation and tiled streams) and `segmentMapTemporalUpdate` (byte `0x82`, pictures 16 and 23 of the segmentation stream). The direct path keeps the same stream-derived values on both classes. Both use the same scratch offsets, host probability adaptation, reference slots and map handling. The public [VP9 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579) calls `reserved5` padding. Its bit meanings and the meaning of byte `0x108` remain unknown.

On Blackwell, setting host-parser setup byte `0x108` to zero produced 35,135 differing RGB pixels across the first two multi-tile displays, followed by a firmware status error. The other six host-parser cases passed. Restoring 6 passed all seven, including 24/24 multi-tile displays. This experiment does not establish what the individual bits mean.

All 97 displayed frames on the GTX 1060 matched VDPAU and libvpx with zero differing RGB pixels. The standalone keyframe accounts for one frame. Each of the moving, display-order, segmentation and multi-tile cases accounts for 24. The display-order stream includes eight hidden pictures subsequently displayed via `show_existing_frame`. Segmentation exercised four map writes, twenty reuses and two temporal updates. The tile test used a 2×2 grid. The VDPAU downloads on both GPUs matched the libvpx files byte for byte.

The GTX 1060 uses application 9 and native EGL for all five cases, including default runs. Its VDPAU and CUVID implementations rejected both Profile 2 streams. The suite skips those depths on this profile. On Blackwell the VDPAU comparison uses application 9 by default. Firmware-parser experiments on the display-order and segmentation inputs reported firmware status errors. Keep the firmware options scoped to the single-tile moving depth tests below.

## Direct firmware parser and native EGL

The moving 640×360 fixtures share the same VRAM allocations for NVDEC output, reference reads and native EGL sampling. On RTX 5070, driver 615.78.08, class CFB0, the following commands each compared 24 displays per depth against the EGL-rendered libvpx reference. Each row had zero differing RGB pixels. The three firmware runs tested 216 displays. The host-parser control added 72.

| Former compatibility option | Input to NVDEC | NV12 | P010 | P012 |
| --- | --- | ---: | ---: | ---: |
| `--vp9-native-display` | Complete coded frame | 24/24 | 24/24 | 24/24 |
| `--vp9-native-zero-header` | Uncompressed header overwritten with zeros, original lengths retained | 24/24 | 24/24 | 24/24 |
| `--vp9-native-omit-header` | Start at compressed header, uncompressed length set to zero | 24/24 | 24/24 | 24/24 |
| `--vp9-native-host` | Application 9, host probabilities and tile payload | 24/24 | 24/24 | 24/24 |

The firmware accepts the compressed header and tiles alone on these streams. GStreamer still parses the original uncompressed header before the experiment to build picture parameters, reference bindings and display order. A VA-API implementation must supply equivalent state. The experiment establishes which bytes NVDEC needs once that state is available. RGB comparison measures native presentation. The default suite independently verifies full-depth samples with application 9.

### Parser state and methods

Select `VP9_WITH_PARSER` (application `0x11`) and control `0x2051`. The parser setup at method `0x5e0` starts with little-endian 32-bit compressed and uncompressed byte counts, two zero words and the observed value `0x40`. Round the submitted length up to 256 bytes and zero the tail. Set the first picture's resolution-change flag, use filter offsets `0x48` and `0x4e` and write `0x41` at setup byte `0x108`. The firmware writes the header skip count during execution. Leave it zero on input.

Keep one parser state allocation across submissions. Relative to the base passed in method `0x5e8`, the four saved contexts occupy slots spaced by `0xf00`. Initialize the default table at `+0x3c00` once with `vp9_reset_probabilities`. Bind the working table at `+0x4b00` to `0x5c0`, counters at `+0x5a00` to `0x5c4` and previous parser state at `+0x8e00` to `0x5e4`. An independent working table stayed empty and the first inter picture returned status 13. The firmware path skips CPU compressed-header decoding and backward adaptation. The comparison harness still waits for each fence.

### Native surface layout

The decisive field on Blackwell is `nvdec_vp9_pic_s.reserved5` at byte `0xeb`. Use 9 for NV12 and 2 for P010/P012. The public header labels it as padding. The bit meanings and portability to other devices remain unknown. Both applications use KBL, `gob_height=0`, and modifier `0x0300000000606011`. The direct tests retained byte pitches 640/1280 and UV offsets `0x3c000`/`0x78000`. No output copy or custom shader addressing is required. [Direct implementation](../src/va/nvdec/vp9_nvdec.c) · [NVIDIA descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579) · [Vulkan trace](vp9-vulkan.md)

## Build the picture inputs for application 9

1. Read the VP90 IVF packet and parse the uncompressed header with GStreamer. This path accepts 8-bit Profile 0 and 10/12-bit Profile 2 4:2:0 keyframes and inter pictures at 640×360. The 2×2 grid is verified at 8 bits.
2. Start from the selected saved frame context, or reset to the default probabilities on a keyframe. Decode the boolean-coded compressed header and apply forward probability updates to a working copy. Pack the result into `nvdec_vp9EntropyProbs_t`. The NVIDIA layout splits off the ninth intra-mode probability and pads coefficient records to four bytes. [VP9 bitstream specification](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [Probability packing](../src/common/vp9_probs.c)
3. Begin the bitstream DMA buffer at the first tile byte after both headers. The descriptor's `stream_len` contains the full packet size as observed in the trace. Leave the rest of the input allocation zeroed. Write the firmware tile geometry as little-endian 16-bit widths and heights in 64×64 superblocks. The single-tile fixtures use one pair with width 10 and height 6.
4. Fill `nvdec_vp9_pic_s` with frame dimensions, strides in samples, quantizer and filter parameters, bit depth and the decoded transform mode. Use the same filter subregion offsets on both classes and the class-specific byte at `0x108` from the table above. The purpose of that extra byte is unknown. [NVIDIA VP9 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

## Submit and verify

| Methods | Bindings and purpose |
| --- | --- |
| `SET_APPLICATION_ID`, `SET_CONTROL_PARAMS` | Select VP9 application 9 and VP9 codec controls. The capture uses the application that takes a host-prepared descriptor and probability table |
| `SET_DRV_PIC_SETUP_OFFSET`, `SET_IN_BUF_BASE_OFFSET`, `VP9_SET_TILE_SIZE_BUF_OFFSET` | Bind the picture descriptor, tile payload and tile geometry |
| `VP9_SET_PROB_TAB_BUF_OFFSET`, `VP9_SET_CTX_COUNTER_BUF_OFFSET` | Bind the working probability table and the GPU-written symbol counters |
| `VP9_SET_SEGMENT_*_BUF_OFFSET`, `VP9_SET_COL_MV*_BUF_OFFSET` | Bind the saved segmentation map and its update destination. Alternate between previous-picture motion vectors and the current picture’s motion-vector destination |
| `VP9_SET_FILTER_BUFFER_OFFSET`, `SET_INTRA_TOP_BUF_OFFSET`, `SET_NVDEC_STATUS_OFFSET`, method `0x4dc` | Bind filtering, intra-top and status buffers. The public header does not name `0x4dc`. The Blackwell inter path requires a valid writable address there. Pascal omits both intra-top and `0x4dc` |
| `SET_PICTURE_LUMA_OFFSETn`, `SET_PICTURE_CHROMA_OFFSETn` | Slots 0–2 read LAST, GOLDEN and ALTREF, and slot 3 writes the current frame. The UV plane starts at `0x3c000` for NV12 and `0x78000` for P010 and P012 in a shared KBL allocation. The plane pitches are 640 and 1,280 bytes respectively |
| `EXECUTE`, semaphore methods | Launch and wait. Check firmware status before detiling and comparing both planes |

The tested VP9 KBL Y and UV planes both place 16-byte tiles in four-row groups inside each GOB. The MPEG-2 and 8-bit AV1 comparators use different intra-GOB layout rules. The resulting VP9 NV12 frame matched libvpx byte for byte. A second generated keyframe with a different chroma pattern and quantizer also matched libvpx exactly. The temporary VDPAU comparison matched libvpx for the suite fixture. [NVIDIA class methods](../open-gpu-doc/classes/video/clc9b0.h) · [VP9 submission and comparison](../src/va/nvdec/vp9_nvdec.c)

## Inter pictures and frame contexts

Resolve LAST, GOLDEN and ALTREF through the eight VP9 refresh slots before submission. Keep the reconstructed surfaces alive and update the slots only after a successful decode. Carry forward the loop-filter reference and mode deltas when a picture does not replace them. The command sequence was recovered from a moving VDPAU trace. Binding method `0x4dc` resolved a null-address write on inter pictures. The exact purpose of that scratch region is unknown.

After the NVDEC fence, use the coefficient, mode and motion-vector counts for backward adaptation on pictures that refresh their frame context with frame-parallel decoding disabled. Adapt from the pre-header probabilities. For keyframes, retain the compressed-header changes to non-coefficient tables alongside the adapted coefficients. A frame-parallel refresh saves the working probabilities without backward adaptation. The 20 probability tables captured from the moving fixture matched the generated inputs byte for byte. [VP9 specification, section 8.4](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf)

All 24 displayed frames in `vp9-inter.ivf` match libvpx byte for byte in display order. The stream contains two keyframes and 22 inter pictures. The suite checks that an inter picture loads a context changed by GPU counts. This fixture displays each coded picture directly. The separate `vp9-display-order.ivf` fixture uses two-pass libvpx encoding with hierarchical ALTREF. It contains four multi-picture superframes and eight hidden pictures. Eight `show_existing_frame` events each display a retained hidden reconstruction without a new decode submission. The other 16 displays come directly from coded pictures. All 24 displayed NV12 frames matched libvpx byte for byte on the tested RTX 5070 and driver 615.78.08. The suite requires a superframe, a hidden picture and a redisplay of a hidden reconstruction. Additional tile layouts, intra-only pictures and other frame context indices remain open. [Codec coverage matrix](nvdec-codec-coverage.md#vp9)


## Segmentation

The direct decoder retains the eight sets of segment feature data and the absolute/delta mode until a coded picture updates them. It fills the descriptor's feature table and packs segment ID tree and temporal prediction probabilities into the probability buffer. These probabilities follow the segmentation header state separately from the frame entropy contexts.

The map belongs to the decoding sequence. NVDEC reads the saved map and can write a replacement into a second buffer. The decoder swaps the map bindings after a successful map update. Reuse pictures leave the saved map bound, even when the picture refreshes reference slots. Temporal updates read the saved map and write a new one. A keyframe or error-resilient reset clears both buffers before decode. [VP9 bitstream specification](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [NVDEC VP9 descriptor and probabilities](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

The generated `vp9-segmentation.ivf` uses libvpx variance AQ and signed segment quantizer deltas. It writes four maps, including two temporal updates, and reuses a saved map on 20 pictures. All 24 displayed NV12 frames matched libvpx byte for byte in display order on the RTX 5070 with driver 615.78.08. The suite requires map writes, map reuse and temporal updates. Absolute quantizer mode, segment filter deltas, forced references and segment skip need dedicated fixtures.

## Multiple tile rows and columns

The direct path copies the parsed row and column log2 values into the picture descriptor. It validates each non-final tile’s 32-bit big-endian length, then passes the original payload and its length prefixes through to NVDEC. The final tile occupies the remainder. Tile geometry comes from the VP9 boundaries in 64×64 superblock units. On the captured CFB0 interface, a multi-tile grid uses a row-major table with the first column repeated on the right and the first row repeated at the bottom. A 2×2 stream therefore sends nine geometry pairs. [VP9 tile syntax, section 6.4](https://storage.googleapis.com/downloads.webmproject.org/docs/vp9/vp9-bitstream-specification-v0.7-20170222-draft.pdf) · [NVDEC VP9 tile-buffer method](../open-gpu-doc/classes/video/clc9b0.h#L298)

The moving `vp9-tiles.ivf` fixture uses a 2×2 grid throughout. The generator uses one libvpx encoder thread because libvpx suppresses tile rows when multiple threads and tile columns are enabled. All 24 displayed NV12 frames matched libvpx byte for byte on the RTX 5070 with driver 615.78.08, and the suite checks both tile axes on every display. [libvpx tile-row configuration](https://github.com/webmproject/libvpx/blob/v1.15.2/vp9/vp9_cx_iface.c#L617-L630)

An exploratory 2×4 stream at the same resolution had alternating one- and two-superblock row heights. The direct path reported a firmware error, and the VDPAU output differed from libvpx. Other grid shapes and uneven geometries need separate verification.

## Profile 2

The Profile 2 descriptor sets `v1.bit_depth` to 10 for P010 or 12 for P012. In the CFB0 traces, `reserved1[2]` is 3 for P010 and 6 for P012. Current and reference stride fields remain 640 samples per plane. The 16-bit storage doubles the byte pitch, UV offset and allocation size. Reference surfaces use the same bit depth and layout as the current reconstruction. Both P010 and P012 use the four-row GOB detiler on each plane. [NVDEC VP9 picture descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

Each generated Profile 2 fixture contains two keyframes and 22 inter pictures that reuse adapted contexts. All 24 P010 frames from `vp9-inter-10bit.ivf` and all 24 P012 frames from `vp9-inter-12bit.ivf` matched libvpx byte for byte in display order on the RTX 5070 with driver 615.78.08. The 12-bit reference is P012LE with 12 significant bits in the high bits of each 16-bit word. Both fixtures verify 4:2:0 decode and reference reads with a single tile. The next section records GPU rendering from both formats.

## Zero-copy DMA-BUF rendering

The former compatibility executable exercised the 8-, 10- and 12-bit moving
VP9 cases with headless EGL rendering through its `--vp9-display` option. Each
reconstruction was allocated once in exportable, uncompressed block-linear
VRAM. The same RM handle supplied the NVDEC destination, the reference slots
and the DRM PRIME export. The renderer waited for the NVDEC fence and kept one
EGL import per displayed reconstruction. The current VA-API check uses native
DMA-BUF export and EGL import for the same fixtures.

The matching DRM device reports `0x0300000000606011` for the generic uncompressed, two-GOB-high block-linear layout. NVIDIA EGL advertises and imports NV12, P010 and P012 with that modifier. Direct external-texture rendering with those native FourCC/modifier pairs produced pixel differences from the linear libvpx references at all three depths on this GPU. An accepted EGL image establishes import compatibility. Pixel comparison establishes whether the format and modifier describe the decoded bytes correctly. [EGL DMA-BUF modifier import](https://registry.khronos.org/EGL/extensions/EXT/EGL_EXT_image_dma_buf_import_modifiers.txt)

The verified renderer wraps the existing RM allocation as a pitched byte view and imports it as `DRM_FORMAT_R8` with `DRM_FORMAT_MOD_LINEAR` (0) at a view pitch of 1,024 bytes. The linear modifier describes that byte view. NVDEC continues to write and read its KBL reconstruction. The GLES shader addresses the four-row GOB layout directly, using a decoded plane pitch of 640 bytes and a UV offset of `0x3c000` for NV12, or 1,280 bytes and `0x78000` for P010/P012. It reconstructs full-depth YUV samples, compares them with a separately imported linear libvpx reference, and renders RGB to the same offscreen target. The CPU reads the rendered comparison mask. The decoded allocations stay GPU-only, with no intermediate detiled image or transfer of decoded pixels. [GLES display and comparison](../tests/va_mpeg2_egl.c)

| Decoder layout | EGL byte view | Displayed frames | Pixels with differing YUV samples |
| --- | --- | ---: | ---: |
| VP9 8-bit NV12 | R8, linear | 24 | 0 |
| VP9 10-bit P010 | R8, linear | 24 | 0 |
| VP9 12-bit P012 | R8, linear | 24 | 0 |

Verified on the RTX 5070 with driver 615.78.08. This is a shader-based display path. Direct scanout remains untested.

## Native VP9 DMA-BUF layout investigation

The [NVIDIA Vulkan Video trace](vp9-vulkan.md) verified direct DMA-BUF sampling of 72 VP9 pictures through native EGL using NVDEC application `0x11`. The historical mismatch results below used `reserved5=0`. The [current direct implementation](#direct-firmware-parser-and-native-egl) selects the native layout on both paths.

The former compatibility probe (`--vp9-native-display`) exported the original
NVDEC reconstruction and tried a composed NV12, P010 or P012 EGL import. The
same VRAM allocation served as NVDEC output and as a prediction reference. EGL
sampled it through a standard external texture and compared the render against
an EGL import of the linear libvpx reference. It allocated no converted video
surface. The measurements below are retained for the layout model; the VA-API
hardware check now exports its own surfaces through DMA-BUF.

### What the export describes

A DMA-BUF FD identifies the allocation. The client also needs the FourCC, pitches, offsets and modifier. The probe exports one RM memory object to an NVIDIA control FD, wraps that allocation as block-linear memory with NVKMS and exports the GEM handle as a PRIME FD. That FD goes into both plane descriptors. The NVKMS wrapper takes the pitch in 64-byte blocks and the block height as the log2 of the number of GOBs. The EGL modifier is built separately from the device capabilities in `DRM_IOCTL_NVIDIA_GET_DEV_INFO` and the chosen block height. Those capabilities describe the device’s generic layout and do not measure the decoded allocation. [Export implementation](../src/va/drm/dmabuf.c) [DRM modifier fields](https://github.com/torvalds/linux/blob/master/include/uapi/drm/drm_fourcc.h)

| FourCC | Storage bits per component | Pitch of both planes | Luma offset | UV offset |
| --- | ---: | ---: | ---: | ---: |
| NV12 | 8 | 640 bytes | 0 | `0x3c000` |
| P010 | 16 | 1,280 bytes | 0 | `0x78000` |
| P012 | 16 | 1,280 bytes | 0 | `0x78000` |

Both VP9 planes have 64-byte-wide, 8-row GOBs. With KBL, a GOB groups four consecutive 16-byte rows at a time. Increasing `gob_height` changes how many GOBs are stacked in each block. The raw DMA-BUF comparison matched all 72 displayed frames at each of the first three settings when its address calculation used the corresponding block height. P010 and P012 retain the high-bit alignment specified by their FourCCs. [VP9 firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

| NVDEC `gob_height` | GOBs per block | Rows per block | Generic KMS modifier on RTX 5070 | Composed native EGL test |
| ---: | ---: | ---: | --- | --- |
| 0 | 2 | 16 | `0x0300000000606011` | Imports with pixel differences |
| 1 | 4 | 32 | `0x0300000000606012` | Same pixel differences |
| 2 | 8 | 64 | `0x0300000000606013` | Same pixel differences |
| 3 | 16 | 128 | `0x0300000000606014` | Import rejected with the test allocation |
| 4 | 32 | 256 | `0x0300000000606015` | Import rejected with the test allocation |

The test fixtures use fixed-size allocations and plane offsets. The larger block heights need larger padding and may need different plane offsets. Their rejection does not establish that EGL lacks support for those heights. A luma-only EGL import with a mismatched block height scrambled the ordering of entire GOBs, in addition to the wrong ordering within a GOB.

### Where EGL and NVDEC disagree

The luma-only test imported the original FD as R8 for NV12 or R16 for P010 and P012, with the native block-linear modifier and luma offset zero. High-entropy VP9 keyframes made it possible to identify the read coordinates by comparing the sample values across every GOB. Within one GOB, the following coordinate-bit maps reproduced every sampled luma pixel. Each row shows where each EGL coordinate bit ends up in the decoded picture. The horizontal coordinate is in **samples**, so GOB width is 64 samples for R8 and 32 for R16.

| EGL view | EGL horizontal bits, low to high | EGL vertical bits, low to high |
| --- | --- | --- |
| R8 | x0 → x0, x1 → x1, x2 → x2, x3 → x4, x4 → y2, x5 → x5 | y0 → x3, y1 → y0, y2 → y1 |
| R16 | x0 → x0, x1 → x1, x2 → x2, x3 → y2, x4 → x4 | y0 → y0, y1 → y1, y2 → x3 |

The mismatch is therefore present before chroma lookup or YUV-to-RGB conversion. Matching pitches, offsets, and block heights leaves this bit permutation intact. EGL advertises sector layout 1 for all three native FourCCs at the tested generic kind. It rejected the uncompressed Blackwell sector-layout alternatives 2 and 3 with `EGL_BAD_PARAMETER`. The measured permutations establish the effective luma layout difference. They do not establish which firmware or hardware subfield could change it. [EGL modifier import and enumeration](https://registry.khronos.org/EGL/extensions/EXT/EGL_EXT_image_dma_buf_import_modifiers.txt)

| Option varied | Observed effect |
| --- | --- |
| NVDEC `tileformat` | TBL and Tile16x16 changed the decoded byte order. The tested generic block-linear and linear imports still mismatched. |
| RM `ATTR_FORMAT` | Pitch and block-linear VRAM allocation attributes yielded the same native EGL pixel mismatch with KBL. Neither made KBL output linear. |
| RM `NVOS46_FLAGS_PAGE_KIND_OVERRIDE` | Explicit pitch kind `0x00` and generic kind `0x06` yielded the same native EGL pixel mismatch. |
| NVKMS wrapping | Changing the wrapper between pitch and block-linear, or changing `genericMemory`, did not repair the mismatch for the same advertised EGL modifier. |
| Direct RM DMA-BUF FD | EGL rejected the VRAM FD from `NV_ESC_EXPORT_TO_DMABUF_FD` with `EGL_BAD_ALLOC` in this test. The NVKMS/PRIME FD imported successfully. |

On the RTX 5070 with driver 615.78.08, the direct probe with KBL and two GOBs per block completed 24 displayed frames at each depth. Native EGL RGB differed in 1,495,326 NV12 pixels, 597,106 P010 pixels and 634,002 P012 pixels across their respective sequences. These counts apply to the original four-row layout. The R8 byte view remains a diagnostic for checking the reconstruction at full sample precision.

### Separate NV12 EGL plane imports

A lossless 640×360 VP9 keyframe with pseudorandom Y, U and V samples was decoded directly into the usual KBL allocation. Each EGL image used the same original PRIME FD and the same 640-byte pitch. R8 used offset zero and dimensions 640×360. RG88 and R16 both used offset `0x3c000` and dimensions 320×180. RG88 returned the two chroma bytes in its sampled red and green channels. For the R16 cross-check, the shader recovered the two bytes from the normalized red channel. GR88 was unavailable on this EGL driver.

With generic sector layout 1 and two GOBs per block, the following equations map EGL's requested coordinates to the VP9 sample coordinates it returned. Coordinates are local to one GOB, with bits numbered from zero. On Y, `x` counts luma samples. On UV, `x` counts interleaved pairs.

```text
Y  x' = (x & 0x27) | ((x & 0x08) << 1) | ((y & 1) << 3)
   y' = ((y & 6) >> 1) | ((x & 0x10) >> 2)

UV x' = (x & 0x17) | ((y & 4) << 1)
   y' = (y & 3) | ((x & 8) >> 1)
```

The equations reproduced all 230,400 R8 texels and all 57,600 UV pairs in each of the RG88 and R16 imports, including the UV padding reads. The UV equation swaps horizontal bit 3 and vertical bit 2. It confirms directly that the bottom green pattern can occur in an isolated UV import with luma entirely outside the sample path.

| Sector layout | Modifier with `h=1`, `g=2`, `k=0x06`, `c=0` | R8 | RG88 / R16 |
| ---: | --- | --- | --- |
| 0 | `0x0300000000206011` | Rejected | Rejected |
| 1 | `0x0300000000606011` | Imports with the Y permutation | Imports with the UV permutation |
| 2 | `0x0300000004206011` | Rejected | Rejected |
| 3 | `0x0300000004606011` | Rejected | Rejected |

All rejections in the table returned `EGL_BAD_PARAMETER`. The EGL modifier query advertised sector 1 at this generic page kind for R8, RG88 and R16. Neither plane has a verified as-is import using the tested uncompressed sector settings. GPU and driver match the composed NV12 test above.

### Matching the VA-API export modifier

The logged string `0x300000000606014d` has vendor byte `0x30` if taken literally. With the trailing `d` removed, `0x0300000000606014` is a valid NVIDIA modifier. It differs from the prototype's `0x0300000000606011` only in block height (16 GOBs instead of 2).

A temporary build set NVDEC's picture-wide `gob_height=3`, used 128-row blocks in NVKMS and EGL, and padded the Y and UV allocations to 384 and 256 rows. The raw view matched all 72 libvpx frames. Native EGL accepted the padded reconstruction exports with the 16-GOB modifier, with exactly the same mismatch counts as the 2-GOB case at all three depths. The fixed-size synthetic allocations in the temporary build still failed at that height. They had not received the larger padding.

The ordinary direct VA-API resolve path populates the exported backing image through a CUDA copy from the mapped CUVID output. Its advertised modifier describes that backing image. [Direct export copy](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/direct/direct-export-buf.c#L1073)

### Power-of-two pitch check

At 640 pixels wide, each NV12 row is 640 bytes in both planes, exactly ten 64-byte GOB columns. The 320 chroma samples are two-byte UV pairs. P010 and P012 use 1,280 bytes per row, exactly twenty columns. The partial GOB relevant to the green pattern is at the bottom of the chroma plane.

A temporary build kept the stream and visible size at 640×360 and set NVDEC's destination and reference strides to 1,024 samples. It adjusted the allocation lengths, UV offsets, NVKMS pitch, EGL pitch and reference row padding accordingly. All 72 frames matched libvpx through the raw byte comparison, with byte pitches of 1,024 for NV12 and 2,048 for P010/P012. Native EGL rendered more than 5.2 million differing RGB pixels per fixture when imported at width 640. Importing at width 1,024 and sampling only the first 640 pixels restored the exact original mismatch counts (1,495,326, 597,106 and 634,002). The result suggests that this native import depends on EGL image width in addition to the stated pitch. Power-of-two padding leaves the intra-GOB mismatch intact.

### Composed NV12 with different plane modifiers

A separate experiment kept luma at `0x0300000000606011` and passed an independent modifier through the EGL plane 1 attributes. The first pass shared one DMA-BUF with UV at `0x3c000`. The second allocated separate Y and UV VRAM objects, used their GPU addresses directly for the destination and all prediction references, and imported both DMA-BUFs at offset zero. For the split allocations, NVKMS wrapped the UV object using the same block height advertised in its EGL modifier. There was no conversion or copy of the decoded planes.

| EGL chroma `h` | GOBs per block | Shared DMA-BUF | Separate DMA-BUFs |
| ---: | ---: | ---: | ---: |
| 0 | 1 | 4,718,977 | 4,718,977 |
| 1 | 2 | 1,495,326 | 1,495,326 |
| 2 | 4 | 4,760,851 | 4,760,851 |
| 3 | 8 | 4,832,925 | 4,832,925 |
| 4 | 16 | EGL rejected | 4,967,271 |
| 5 | 32 | EGL rejected | 5,009,283 |

Counts are differing RGB pixels summed across all 24 displayed NV12 frames, compared against native EGL sampling of the linear libvpx reference. The table uses sector layout 1 for both planes. Changing only chroma to sector layout 0, 2 or 3 was rejected with `EGL_BAD_PARAMETER` at every tested height, for both allocation modes.

The tested VP9 firmware descriptor has one picture-wide `gob_height` field. It remained at zero, which produced two-GOB blocks in both planes in the raw comparison. The sweep varied how EGL interpreted UV and, for a separate UV object, how NVKMS wrapped it. No separate chroma block-height control was identified in the VP9 descriptor. Mixed EGL modifiers are accepted for several configurations, but the matching block height still has the fewest errors and the intra-GOB problem remains.

### Green blocks at the bottom of NV12

The frame 0 capture has nonzero chroma samples across UV rows 176–179 and zero-filled padding across rows 180–191. The last visible UV GOB covers rows 176–183. Its upper four rows contain valid chroma, and its lower four rows contain padding.

The native EGL screenshot shows alternating 16-pixel-wide strips in the bottom eight luma rows. In the affected strips, every pixel is green and differs from the reference. Each interleaved NV12 UV pair is a 16-bit element and covers two luma pixels horizontally. Applying the measured R16 permutation, which swaps horizontal coordinate bit 3 with vertical bit 2 within the GOB, predicts that every other group of eight UV pairs lands in padding. This accounts for the observed 16×8 luma pattern. The screenshot and raw dump support an intra-GOB address mismatch that crosses into padding. They provide no evidence that the plane base offset is wrong.

### VP9 descriptor candidates for native EGL layout

The HEVC trace uses `reserved6` at descriptor byte `0x71` to select a layout that EGL imports correctly. The closest identified VP9 candidate on CFB0 is `reserved1[2]` at byte `0x43`. Its captured values for NV12, P010 and P012 are `0x00`, `0x03` and `0x06`. The public VP9 header does not define the bits in this byte. [VP9 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L603) [HEVC comparison](hevc-nvdec.md#verification)

| Field tested | Outcome against native EGL rendering of libvpx |
| --- | --- |
| `reserverd_surface_format`, values 0–7 | No change to the mismatch counts at any depth |
| `reserved1[0]` and `reserved1[1]`, individual bits and values 3 and 9 | No change to the mismatch counts |
| `reserved1[2]` OR `0x10` or `0x20` | Initial sweeps completed with zero RGB differences on the final 23 of 24 pictures at each depth, including the second keyframe. The first picture mismatched. Repeat experiments sometimes rejected the first P picture with firmware error status 11. |
| `reserved1[2]` with the candidate bits set only on the first picture | The entire sequence retained the original native EGL mismatch counts. |

The first NV12 allocation dumped through the R8 view was byte-for-byte identical with `0x10` added and with the unmodified byte. Its visible samples matched the libvpx frame under the original four-row map. Changing first-picture flags, reference bindings, the descriptor extension byte or import timing did not produce a verified native result from the first frame. The isolated replay below tests whether the candidate bits change the first reconstruction or its use as a reference.

#### CUVID writer and isolated key/inter replay

On the RTX 5070 with driver 615.78.08, `SET_DRV_PIC_SETUP_OFFSET` identified four CPU-mapped setup buffers that CUVID used in rotation. A hardware watchpoint on byte `0x43` of a reused buffer stopped at the descriptor copy. A second watchpoint on the source stack byte, at `rsp+0x83` with the descriptor starting at `rsp+0x40`, stopped at the actual write. These addresses are relative to the loaded `libnvcuvid.so.1` image with build ID `ea22942ca28b3ea932853e46b59c35aadececcf2`.

| Library offset | Observed operation |
| --- | --- |
| `0x3fa45` | Calls the format helper at `0x3bb30` with a constant first argument of `1` and the picture bit depth as the second argument |
| `0x3fa64` | Writes the returned byte at descriptor offset `0x43` |
| `0x3fd13` | Copies the stack descriptor into the GPU-visible mapping |

The helper selects a code from a format table. Its first argument is consistent with NVIDIA's chroma-format enum, where `1` denotes 4:2:0. The helper also has distinct rows for inputs `2` and `3`. This VP9 caller uses `1` for every tested depth and the trace observed `0x00`, `0x03`, and `0x06` on both key and inter pictures. The helper returns these complete codes for 4:2:0, with no `0x10` or `0x20` flag added by the writer on this path. The other helper rows were identified in the disassembly. VP9 support for those rows was outside the replay. [NVIDIA chroma-format enum](https://github.com/NVIDIA/video-sdk-samples/blob/master/Samples/NvCodec/NvDecoder/cuviddec.h)

The replay used the first two packets of each moving 8-, 10-, and 12-bit fixture, a fresh RM/NVDEC session per case, and the same exportable VRAM allocations as the native EGL probe. A diagnostic CPU mapping captured each allocation after the decode fence and before EGL sampling. The controls decoded 920 macroblocks per frame and matched both libvpx frames exactly under the four-row GOB map. Each row below was run three times at every depth. Masks were ORed with the baseline format code.

| Mask on keyframe | Mask on first inter frame | Raw keyframe | First inter frame |
| --- | --- | --- | --- |
| 0 | 0 | Baseline | Matches libvpx under the four-row map |
| `0x10`, `0x20`, or `0x30` | 0 | Identical to baseline | Byte-identical to baseline inter frame |
| 0 | `0x10`, `0x20`, or `0x30` | Identical to baseline | Firmware status 11, zero decoded macroblocks. Destination is a byte-for-byte copy of the keyframe |
| `0x10`, `0x20`, or `0x30` | Same as keyframe | Identical to baseline | Same status and copied destination |

Native EGL retained its baseline mismatch for successful submissions. A separate diagnostic import of the rejected inter outputs also showed mismatches at all three depths. The byte-for-byte copies are consistent with error concealment. These isolated runs establish that the masks leave the keyframe layout intact and that inter submissions with the masks fail before producing a valid inter reconstruction. The internal reason for status 11 remains unknown.

The [firmware inspection](nvdec-firmware.md) traces VP9 layout register programming on Tegra194 and records the open question for the GB205 CFB0 descriptor consumer.

## CUVID mapped output

A batch GDB trace of `libnvcuvid.so.615.78.08` on the RTX 5070 showed one CUDA kernel launch inside every observed `cuvidMapVideoFrame64` call for each 640×360 moving fixture. The first two kernel arguments were device pointers to the source planes. They changed with the picture index. The third pointer was the address returned by the map call and was reused across sequential maps.

| VP9 depth | CUDA kernel in the map call | Source UV pointer minus Y pointer | Mapped pitch |
| --- | --- | ---: | ---: |
| 8 | `ConvertNV12BLtoNV12` | `0x3c000` | 1,024 bytes |
| 10 | `ConvertP016BLtoP016` | `0x78000` | 1,536 bytes |
| 12 | `ConvertP016BLtoP016` | `0x78000` | 1,536 bytes |

The source plane separations match those of the direct NVDEC fixtures. CUVID's pitch-linear pointer comes from a separate, reusable output allocation. The CUDA launch is inside CUVID, before any transfer by FFmpeg. With the full streams, all 24 mapped frames per depth matched the libvpx reference bytes. The 12-bit comparison used CUVID's P016 container directly, with the same high-bit-aligned bytes as the P012 reference.

To reproduce, trace `cuModuleGetFunction`, `cuvidMapVideoFrame64` and `cuLaunchKernel` while running FFmpeg with `-c:v vp9_cuvid` on the moving IVF fixtures. Correlate the CUDA function handle with its registered symbol name and compare the first three kernel arguments with the map return pointer and pitch. This measured the conventional map API. NVIDIA documents separately registered opaque block-linear CUDA arrays, whose direct output path was outside this test. [NVIDIA NVDEC programming guide](https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html#nvdec-direct-output-to-block-linear-cuda-arrays)

### Comparison with progressive MPEG-2

The same single 640×360 `testsrc2` source frame was encoded as progressive MPEG-2 and lossless VP9. On driver 615.78.08, `cuvidMapVideoFrame64` dispatched `ConvertNV24toNV12` for MPEG-2 with a `64×1×1` CUDA block, and `ConvertNV12BLtoNV12` for VP9 with a `64×2×1` block. Both grids were `3×90×1`. Both launches received separate Y and UV device addresses with a separation of `0x3c000`, and both returned their third argument as a pitch-linear NV12 pointer with 1,024-byte pitch. Each map made one observed kernel launch.

The kernel-only dumps of the same two encodings have the same 640-byte source pitch and block geometry. Within a GOB, MPEG-2 stores eight consecutive rows of each 8-byte luma group and each 16-byte UV group. VP9 stores groups of four 16-byte rows for both planes. Applying the other codec's detiler produced large pixel differences against each stream's own software reference. An embedded SM90 build of the CUVID kernels also shows distinct global-load address calculations. The running Blackwell kernels' full address arithmetic was not independently reconstructed from machine code. The MPEG-2 kernel's name does not establish a packed NV24/4:4:4 source format. [MPEG-2 CUVID trace](mpeg2-nvdec.md#cuvid-map-conversion-and-reference-lifetime)

## VA-API on RTX 5070

The [VA frontend](../src/va/va/decode/vp9.c) accepts 4:2:0 Profile 0
(8-bit NV12) and Profile 2 (10-bit P010 or 12-bit P012),
`VADecPictureParameterBufferVP9`, one `VASliceParameterBufferVP9` and one
slice-data buffer. It validates the VA fields against the uncompressed header
it parses from the slice data, including the reference indices, sign biases,
loop-filter and quantizer fields, segmentation updates, tile geometry and
partition lengths. FFmpeg sends the complete frame starting with the
uncompressed header. `show_existing_frame` pictures are expanded by FFmpeg
before this path; the driver handles hidden pictures and redisplayed reference
surfaces normally.

The [NVDEC backend](../src/va/nvdec/vp9_nvdec.c) selects application 9 and
host probability parsing, as on the direct path. The compressed-header
probability update and backward adaptation are shared through
[src/common/vp9_probs.c](../src/common/vp9_probs.c). Persistent frame contexts,
loop-filter deltas and segmentation feature sets live in the decoder state.
A per-context worker waits for each preceding decode fence, adapts its symbol
counts and prepares the next job's probability table and compressed-header
descriptor fields before releasing an NVDEC host gate, so VP9 submissions can
queue without blocking on GPU completion. The segmentation-map buffers are
cleared on sequence resets by a copy-engine constant-zero fill after the
preceding decode and before the current gate is released; the host does not
write the shared scratch allocation. The map and motion-vector bindings swap
after successful use, and queued submissions read the previous job's
finalized swap state.
Scratch is a decoder-owned coherent system allocation sized from the active
geometry: 32 bytes per superblock for each segmentation map, 2048
bytes per superblock for each motion-vector field, `(3072 + 256) * h64 * fmax`
bytes for the filter left/tile-edge area plus `8192 * (w64 + 2)` above rows,
a 64 KiB minimum intra-top buffer and a `(ceil(width / 128) + 1) * 16384`-byte
buffer for method `0x4dc`. The descriptor's dynamic filter offsets are
`12 * h64 * f1` and `13 * h64 * f1` in 256-byte units, where `f1` is the
maximum of one and `(1 << log2_tile_columns) - 1`. The setup extension at
byte `0x108` uses `ceil(width / 128) + 1` on CFB0. On Pascal the optional
intra-top and `0x4dc` methods are omitted and the layout selectors and
extension remain zero.

VA surfaces use the existing native two-GOB tiled block-linear layout with
modifier `0x0300000000606011` on the RTX 5070. NV12 exports as R8/RG88
layers; P010 and P012 export as R16/RG1616 layers on NVIDIA. P010 keeps its
composed format, while a P012 surface is described as P016 in the export
descriptor and composed layer so Firefox accepts it; surface attributes and
`vaQueryImageFormats` still advertise P012. The presentation hint prefers
the native block-linear layout for P010 and P012 as well as NV12 on the same
GPU; the planner lets the decoder accept that exact destination directly or
fall back to a conversion destination from the client modifier list and memory
placement.
`vaQueryImageFormats` advertises NV12, P010 and P012 when the device supports
those formats.

Firefox 162 on the RTX 5070 loaded the driver and kept VP9 Profile 0 8-bit and
Profile 2 10/12-bit media on `vp9_nvdec`. Frames sampled from 640×360 clips at
five positions matched Firefox software playback within GPU/CPU conversion
differences (worst channel delta 14, PSNR at least 34 dB).

The [native EGL comparison](../tests/hardware.py) decodes the five original Profile 0
fixtures plus generated 284×160, 398×258, 1920×1080, repeated
keyframe and error-resilient streams, and Profile 2 10-bit and 12-bit streams
at 640×360 and 284×160. The RTX 5070 (GB205, driver 620.85.02) matched all 261
displayed frames against libvpx with zero differing samples through native
NV12, P010 and P012 EGL import. The GTX 1060 (GP106, driver 470.256.02,
modifier `0x03000000004fe011`) matched all 189 Profile 0 displayed frames
through native NV12 EGL and matched the split-plane fixture; Profile 2 was
skipped because that installation does not advertise it. The 640×360 Profile
0 fixture also passed with split-plane exports (`NVD_SPLIT_PLANES=1`) on the
RTX 5070. Linear and cross-GPU Profile 2 presentation remain unverified.
Other grid shapes and malformed streams need targeted fixtures.

The Meson `regression-vp9` suite matched 361 displayed frames in 32 cases
on the RTX 5070 with driver 620.85.02. This includes repeated modes and a
24-frame 284×160 Profile 2 P010 stream with GOP 12. The longer run covers
the frame range where the [historical small-surface test](nvdec-small-surfaces.md)
diverged. The original failing bitstream has not been established as identical.

### Additional VA reference and tile fixtures

On the RTX 5070 with driver 620.85.02, the 640×360 intra-only test matched
libvpx on both displayed frames. Between the displays, a hidden intra-only
picture replaces LAST with a horizontally mirrored image. The final inter
picture uses that reference. Both displays stay the same size.

VP9 and AV1 share a layout check that tests each reference against its
own reconstructed dimensions. VP9 programs each slot's pitch in samples
and its own luma and chroma addresses. All slots must use compatible
tiling because the VP9 descriptor has one GOB height for the picture.

### Cross-context reference reuse

FFmpeg creates a new VA context at each coded size change. In the
640×360 → 384×216 → 640×360 fixture, both previous decoders closed
after successful job retirement. The final inter picture uses the
384×216 hidden picture as LAST and the first 640×360 picture as both
GOLDEN and ALTREF. The reverse fixture uses a 640×360 LAST for a
384×216 inter picture.

An error-resilient inter picture can use a retired VP9 reconstruction
from another context on the same device. The parsed error-resilient
flag selects the existing probability and segmentation reset paths.
Submission synchronously retires pending foreign writers, checks that
each selected write still matches and reserves the reconstruction for
reading until the consuming job retires. A busy producer context returns
`VA_STATUS_ERROR_SURFACE_BUSY`. Failed writes cannot be used. The writer
can remain alive or have already been destroyed. This reset path needs no history transfer.

For non-error-resilient inter pictures a fresh decoder can continue one
drained sequence on a coded size change. The sequence retains all four
probability contexts, loop-filter deltas, segmentation data and previous
picture flags. The new decoder clears its own GPU workspace on resize.
The producer releases the sequence only after successful retirement and
final probability adaptation. Each selected reference must belong to the
same sequence and match the last writer job recorded for its VP9 slot.
A second consumer cannot claim a live sequence. Same-size handoff would
also require GPU map migration. A fresh intra-only picture with no
reference anchor must reset all probability contexts.

Two Profile 0 tests resize from 128×72 to a hidden 124×68 inter picture
and back. One refreshes LAST and the other refreshes no slot. Both
displayed frames in each matched libvpx through native NV12 EGL on the
RTX 5070 with driver 620.85.02. In the no-refresh test, omitting the
hidden picture changed the second libvpx display despite identical
reference pixels.

The pending-writer check delays destruction of the first two VA contexts
until the third is destroyed. On the RTX 5070 the debug log confirmed
retirement of the hidden 384×216 LAST writer during the final submission.
Both displays matched libvpx through native and split-plane EGL.

Both error-resilient Profile 0 fixtures matched libvpx on both displayed frames on the
RTX 5070 with ordinary FFmpeg context recreation, including split-plane
EGL export. Direct FFmpeg NV12 downloads without the interposer also
matched libvpx byte for byte in both directions. The hardware suite
also runs each fixture with a test interposer that retains a single
640×368 context while FFmpeg replaces the surface pool. Mixed-size
Profile 2 references remain unverified on hardware.

### Additional VA tile fixtures

Six frames each matched libvpx with 4×1 tiles at 1088×384 (NV12), 4×4 at
1024×512 (P010), and 1×4 at 398×512 (P012). The P010 and P012 cases also
matched through split-plane EGL import. FFmpeg header traces confirmed all
three grid shapes. Four-row streams at 1088×520 (P010, four columns) and
398×520 (P012, one column) failed at surface synchronization. At that height
nine superblock rows are split across four tile rows. The cause remains open.
