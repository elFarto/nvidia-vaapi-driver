# AV1 through NVIDIA RM and NVDEC

A kernel-only replay decoded the first AV1 keyframe from [the SMPTE fixture](../samples/smptebars_av1.mp4) on a GeForce RTX 5070 with NVIDIA driver 615.78.08. The RM submission used the same GPFIFO setup as [MPEG-2](mpeg2-nvdec.md), with AV1-specific methods and buffers. After CPU detiling for verification, all 345,600 NV12 bytes matched both NVIDIA CUVID and dav1d. The replay consumed captured firmware parameters and probability-table data. Generating those inputs from an arbitrary AV1 stream remains open.

## Capture and reference

Remux a single packet to IVF and generate the two independent reference files. IVF carries the OBU stream with a short file and packet header, so the replay does not require an MP4 demuxer.

```sh
ffmpeg -v error -i samples/smptebars_av1.mp4 -map 0:v:0 -frames:v 1 -c:v copy -f ivf key.ivf
ffmpeg -v error -c:v av1_cuvid -i key.ivf -frames:v 1 -pix_fmt nv12 -f rawvideo cuvid.nv12
ffmpeg -v error -c:v libdav1d -i key.ivf -frames:v 1 -pix_fmt nv12 -f rawvideo dav1d.nv12
cmp cuvid.nv12 dav1d.nv12
```

Use [rmtrace](../src/trace/rmtrace.c) on the CUVID run to collect the RM memory handles and GPU mappings. A GDB breakpoint at the entry to `cuvidMapVideoFrame64` stops after the AV1 decode submission and before CUVID prepares the pitch-linear output. Dump the readable `/dev/nvidiactl` mappings at that point. Join each explicit `RM_MAP_MEMORY` call to the following `mmap` and to `RM_MAP_MEMORY_DMA` by client and memory handle. Find the video pushbuffer by scanning for the application and control packet pair below. Compare the captured input stream against the IVF packet and the descriptor against the firmware header before replaying. The trace was used to discover the command stream. No CUDA or CUVID calls were used during replay.

## Firmware inputs for the first keyframe

| Input | Captured value |
| --- | --- |
| `nvdec_av1_pic_s` | 572 bytes on the checked-in ABI. Frame type 0, shown, coded frame 640×360, 8-bit 4:2:0, 64×64 superblocks, one tile, base Q index 96, film grain disabled. `current_frame.stride[]` is `{40,40}` in 16-byte units. |
| AV1 stream buffer | 905 bytes. The 928-byte IVF payload begins with temporal delimiter and sequence/frame header data. The stream passed to NVDEC starts 23 bytes into that packet and contains the tile bytes through packet end. |
| Tile record | At descriptor allocation `+0x300`, first bytes `0a 06 00 00 00 00 89 03 00 00 00 00 00 00 00 00`. This record combines the superblock dimensions (10×6) with stream bounds 0 and 905. The in-tree header defines multiple tile record versions. Preserve the captured layout for this replay. |
| Other descriptor-relative buffers | Global motion `+0x1300`, film grain `+0x1400`, status `+0x4700`. |
| Probability tables | Two separate `0x3000`-byte mappings are used by the read and write methods. The read data is an input to entropy decoding. It still needs to be reproduced from public AV1 defaults or traced to its initialization path. |
| Filter scratch | Relative offsets from `SET_FILTER_BUFFER_OFFSET` in units of 256 bytes, in descriptor order, were `0, 0x5a, 0x8a, 0x3d2, 0xc2, 0x40e`. Preserve the footprint of the captured mapping while validating any changes. |

[NVIDIA picture descriptor, reference, tile and scratch definitions](../open-gpu-doc/classes/video/nvdec_drv.h#L1452)

## Commands in capture order

Create the `0xcfb0` decoder as a child of the Blackwell `0xca6f` channel and bind it with `SET_OBJECT`. The captured CUVID channel used subchannel 4 for NVDEC. The standalone replay used subchannel 2, where the prototype had already selected the decoder. CUVID programmed watchdog `0x186a00` and used host acquires on its own synchronization buffers. The replay used the prototype's serial submission and its own completion semaphore.

For each address row, CUVID used a non-incrementing packet with two dwords. For the observed subchannel 4 the header is `0x60028000 | (method >> 2)`. The first payload is the low dword of the byte VA shifted right by 8 and the second was zero at the captured addresses. During replay the pairs were regenerated from the new aligned VAs. The traces all use addresses below 1 TiB, so the handling of higher VA bits remains unverified. The application, control, picture index and execute rows use the ordinary incrementing packet with a single payload.

| Method(s) | Captured value or byte VA | Purpose |
| --- | --- | --- |
| `SET_APPLICATION_ID` (`0x200`) | `0x12` | Observed application ID. The in-tree C9B0 application-ID enums do not name this value. |
| `SET_CONTROL_PARAMS` (`0x400`) | `0x5205a` | AV1, GPU timer, error concealment, MB timer, event logging, and production run environment per the C9B0 fields. |
| `SET_DRV_PIC_SETUP_OFFSET`, `SET_IN_BUF_BASE_OFFSET` | `0x120049000`, `0x120180000` | Firmware descriptor and tile payload. |
| `SET_PICTURE_LUMA_OFFSETn`, `SET_PICTURE_CHROMA_OFFSETn`, alternating for `n=0..6` | `0x120400000`, `0x12063c000` for each pair | Picture plane bindings. The capture repeats the same pair on this keyframe. It does not establish inter-picture slot assignments. |
| `SET_COLOC_DATA_OFFSET`, `SET_NVDEC_STATUS_OFFSET`, `SET_PICTURE_INDEX` | `0x1200e0000`, `0x12004d700`, `0` | Collocated data, hardware status area and first picture index. |
| `SET_TILE_SIZE_BUF_OFFSET`, `AV1_SET_GLOBAL_MODEL_BUF_OFFSET`, `AV1_SET_FILM_GRAIN_BUF_OFFSET` | `0x120049300`, `0x12004a300`, `0x12004a400` | Tile geometry/stream record, global motion and film-grain storage. |
| `AV1_SET_SEGMENT_READ_BUF_OFFSET`, `AV1_SET_SEGMENT_WRITE_BUF_OFFSET` | `0x1200e0000`, `0x1200e4000` | Segmentation state input and output. |
| `AV1_SET_COL_MV{0,1,2}_READ_BUF_OFFSET`, `AV1_SET_COL_MVWRITE_BUF_OFFSET` | `0x1200e0000` for all four | Temporal motion-vector input and output. The keyframe does not exercise inter-frame reads. |
| `SET_FILTER_BUFFER_OFFSET`, `SET_INTRA_TOP_BUF_OFFSET` | `0x120120000`, `0x120163800` | Filtering and intra top scratch. |
| `AV1_SET_PROB_TAB_READ_BUF_OFFSET`, `AV1_SET_PROB_TAB_WRITE_BUF_OFFSET` | `0x12002e000`, `0x12002b000` | Entropy probability table input and output. |
| Method `0x4dc` | `0x120161a00` | Points inside the captured filter allocation. Exact purpose remains unconfirmed. |
| `SET_PICTURE_LUMA_OFFSET8`, `SET_PICTURE_CHROMA_OFFSET8` | `0x120400000`, `0x12063c000` | Same planes again. The role of slot 8 relative to slots 0–6 needs an inter-frame trace. |
| `EXECUTE` | `0` | Launch decode. Follow with an NVDEC semaphore release at a valid fence VA and wait for completion. |

[NVIDIA NVDEC methods and fields](../open-gpu-doc/classes/video/clc9b0.h) · [NVIDIA pushbuffer packet definitions](../open-gpu-doc/classes/host/clc46f.h)

## Replay and compare

The standalone probe remapped the captured setup, stream and probability-table data into a 2 MiB system-memory scratch mapping. Offsets within that mapping were derived by subtracting `0x120000000` from the old scratch address. Scratch areas outside the captured input blocks were initially zero, and the captured status prefix was cleared before launch. The two old plane addresses were relocated to one fresh `NV01_MEMORY_LOCAL_USER` allocation of `0x5a000` bytes with Y at offset 0 and UV at `0x3c000`. The prototype initialized the GPU page tables and signaled a new fence. This confirms that the two AV1 plane methods can address planes within a single allocation for this keyframe.

The capture had `tileformat=1` and `gob_height=0`. The relocated output matched the MPEG-2 progressive byte layout, with pitch 640, two GOBs stacked per block, 8-byte luma tile rows and 16-byte UV tile rows. The comparison used the same detiler as the MPEG-2 diagnostic dump. The first four status dwords after replay were `0, 0, 0x1f8, 0`. The generic status header labels those fields, but the pixel comparison is the correctness check. The NV12 SHA-256 was `5110073c1f25b80b1277c2282f10c66f7a14a972d32b758d42178e0518253735`.

The matching byte layout makes the MPEG-2 DRM modifier a candidate for AV1 8-bit 4:2:0. This experiment verified reconstructed pixels through CPU readback. AV1 DMA-BUF import, reference reads and 10-bit output still need hardware tests.

## Remaining AV1 work

The next independent replay should generate the descriptor, tile bounds and initial probability table from public input data. For inter pictures, trace a moving stream that refreshes multiple reference slots. Track the eight AV1 reference-map entries separately from the seven active references. A reference may carry a reconstructed surface, entropy state, a segmentation map and temporal motion-vector data. Use the primary-reference mapping to identify which state is inherited and verify that `show_existing_frame` can present a retained reconstruction without a new decode. Then test multi-tile frames, 10-bit surfaces, film grain and DMA-BUF import. [Firmware reference and scratch definitions](../open-gpu-doc/classes/video/nvdec_drv.h#L1414) · [VA-API reference-slot mapping in nvidia-vaapi-driver](https://github.com/elFarto/nvidia-vaapi-driver/blob/443050726fdb30888a2ced1cea1c5d036ea3b15c/src/av1.c#L432)

## 10-bit keyframe and VDPAU IntraBC

The initial 10-bit experiment replayed the first keyframe of a moving stream. Its IVF packet had 3,911 bytes and its single tile occupied the final 3,880 bytes. The setup came from the NVIDIA VDPAU submission, bounded by the tile-stream address. The current suite generates its keyframes and builds their descriptors at runtime. The 10-bit destination uses a 1,280-byte pitch and UV at byte offset `0x78000`. The P010 luma uses 16-byte tile rows. Chroma uses four-row groups within each GOB. The diagnostic comparator checks the full P010 bytes against dav1d. The direct 10-bit modifier and display import still need verification.

On driver 615.78.08, the original SMPTE AV1 keyframe crashed in the NVIDIA VDPAU library at ELF offset `0x4fb40`. The failing load reads the pitch at offset `0x90` through a null reference-surface pointer. The bitstream enables intra block copy (IntraBC) and the VDPAU client supplies invalid inter-reference handles for the intra picture. The trace client now copies the AV1 Main picture parameters and supplies the target surface in missing active-reference entries on IntraBC intra pictures for this driver release. It leaves the reference map, primary reference, valid reference entries and compressed tile data intact. The capture log records when the workaround applies. [FFmpeg VDPAU AV1 reference mapping](https://ffmpeg.org/doxygen/8.0/vdpau__av1_8c_source.html)

The tests confirmed byte-identical output for the original keyframe through the workaround. VDPAU also captured the moving 8- and 10-bit streams. The decoded moving 8-bit output diverged from dav1d starting at displayed frame 14, so a completed trace does not establish pixel correctness for inter pictures. In a full SMPTE AV1 run the client stalled after writing 245 of 300 frames. Of the 245 complete frames, 126 matched dav1d. This is separate from the initial null-pointer crash.

The first captured 10-bit inter picture programs reference slots 0–6 with the preceding reconstruction and uses slot 8 for a new destination. Its CDF read/write, segmentation and motion-vector bindings differ from the keyframe. A general direct decoder needs to derive those bindings across reference refreshes and hidden/show-existing frames, keep the per-picture auxiliary state alive, and build the descriptor and tile records from the stream. The direct inter-picture path below uses those bindings.

## Stream parsing and reference planning

The direct keyframe tests use GStreamer's AV1 codec parser to read IVF packets, sequence and frame headers and tile bounds. They generate the CFB0 descriptor, tile record and identity global-motion records without loading the original setup dumps. The tested 8-bit and 10-bit keyframes reproduce their captured setup blocks byte for byte. The two capture paths disagree on several undocumented fields, including `reserved_stat` and the byte at `+0x244`. The builder retains the validated values for these cases.

For each moving fixture, the parser produces 26 coded pictures and 24 display events. Six display events use `show_existing_frame` and resolve to an earlier reconstruction without a new picture submission. The planner follows the eight refresh slots, seven named references, primary reference, and the CDF state saved by each picture. For frames that start from defaults it selects the quantizer category from `base_q_idx`. The default selection and subsequent CDF update follow the AV1 decoding process. [AV1 specification, default coefficient CDF selection](https://aomediacodec.github.io/av1-spec/av1-spec.pdf#page=170)

Each moving fixture selects default category 2 six times and category 3 twice. In the checked-in `libvdpau_nvidia.so` build (SHA-256 `88693ff5908cb3010e7927061077ac8580dded9374ba5b4b96ad35dce690d210`), the CPU initialization helper at ELF offset `0x53d80` writes a packed `0x3000`-byte NVDEC CDF image from a quantizer input. Its outputs change at 21, 61 and 121. Running that helper offline with quantizer input 61 reproduces `av1-key.cdf` byte for byte. Input 121 produces `av1-default-q3.cdf` (SHA-256 `2c0c9c2a605568c18c41c62f31e5b60347912cb546e674e2fe0593a551078465`). The former compatibility decoder selected the seed from the parsed quantizer category and read the packed fixture directly. The VA backend uses the same tables compiled into [src/common/av1_cdf.c](../src/common/av1_cdf.c) and does not load the NVIDIA userspace library. The added 10-bit keyframe with base quantizer 220 validates the category-3 table against dav1d.

## Direct inter-picture submission

The former direct compatibility suite decoded both moving IVF fixtures on the RTX 5070 with driver 615.78.08. Each run submits 26 coded pictures and compares 24 displayed pictures byte for byte against dav1d. Six display events in each fixture reuse an existing reconstruction without another submission. Hidden pictures are retained for prediction and are compared when the stream asks to display them.

- Luma and chroma methods for slots 0–6 bind the seven named references. Slot 8 binds the new reconstruction. Decode order follows the stream, and output follows `show_frame` and `show_existing_frame`.
- Each reconstruction keeps separate CDF, temporal motion-vector and segmentation buffers. The CDF read address selects a default seed or the saved output identified by the parser's CDF lineage. The CDF write address is distinct from the read address. Segmentation reads use the primary reference's saved map. If segmentation is enabled and a frame inherits the map without updating it, the reconstruction retains the prior map's identity. The segmentation fixture uses libaom variance AQ to exercise these bindings with active segmentation. The NVDEC descriptor stores the magnitude of a negative ALT_Q delta in the feature table and sets the corresponding bit in `segment_quant_sign`.
- The temporal motion-field descriptors use the saved source picture's order hint relative to that source's own seven reference hints. The tested CFB0 path follows AV1 projection order, suppresses LAST for an overlay, allows at most two backward projections and omits sources more than `MAX_FRAME_DISTANCE` (31) order hints away. LAST2 can fill a remaining slot if fewer than two backward sources have been selected. [AV1 motion-field estimation](https://aomediacodec.github.io/av1-spec/#motion-field-estimation-process)
- When a tile is shorter than 16 bytes, pad the backing stream to 16 bytes and report that length in the descriptor. Keep the tile record's end offset at the original tile length. The moving fixtures include a short tile that exercises this difference.
- Each global motion record contains the six matrix elements followed by the four reduced shear coefficients derived from AV1 sections 7.11.3.6-7.11.3.7. They match the CUVID descriptor records for rotzoom references. The FFmpeg FATE `frames_refs_short_signaling.ivf` stream (640×360, 50 displays) matched dav1d exactly on the RTX 5070 with driver 620.85.02; it combines short reference signaling with rotzoom global motion and nonzero shear.

The test harness retains at most 32 reconstructions and performs synchronized CPU readback for comparison. The verified scope is 640×360 single-tile AV1 Main 4:2:0 at 8 and 10 bits, using the tested CFB0 firmware and initial CDF categories 2 and 3. Other profiles and tile layouts and direct AV1 DMA-BUF presentation need separate verification.

The 8-bit segmentation fixture writes four maps and displays 21 frames whose reconstructions reused a primary-reference map without updating it. All 24 displayed NV12 frames matched dav1d byte for byte on the RTX 5070 with driver 615.78.08. The suite requires both a map write and a displayed map reuse so that a change in encoder behavior cannot silently remove coverage.

The 8-bit temporal segmentation fixture uses variance AQ, an eight-frame lookahead and disabled loop restoration. With `segmentation_update_map` and `segmentation_temporal_update` both set, NVDEC reads the primary reference’s retained map and writes a separate map for the new reconstruction. The second displayed temporal update uses the map written by the first. The suite requires a displayed update with that dependency and checks all 20 displayed NV12 frames byte for byte against dav1d. This passed on the RTX 5070 with driver 615.78.08. [AV1 segmentation semantics](https://aomediacodec.github.io/av1-spec/av1-spec.pdf#page=176)

The direct decoder packs the parsed Y, U and V restoration types and unit sizes into the NVDEC picture descriptor. The firmware reads the restoration unit parameters from the tile stream and uses the existing restoration region in the filter scratch buffer. The 8-bit restoration fixture exercises Wiener and self-guided filtering, including chroma. Eight of its 24 displayed frames signal restoration, including seven inter frames. All 24 matched dav1d byte for byte on the RTX 5070 with driver 615.78.08. The suite requires a displayed inter frame with restoration enabled. [NVDEC descriptor and scratch definitions](../open-gpu-doc/classes/video/nvdec_drv.h#L1574)

AV1 super-resolution uses the coded width for tile geometry and the current-frame descriptor, and the upscaled width for the destination pitch and stored references. The decoder derives the horizontal filter step and initial phase separately at luma and chroma widths. It scales reference prediction from the stored width to the current coded width and skips temporal motion projection from references with a different coded block grid. NVDEC writes the upscaled picture into the same surface retained for display and prediction. [AV1 upscaling process](https://aomediacodec.github.io/av1-spec/#upscaling-process) · [NVDEC picture descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1495)

The SVT-AV1 fixture codes 394×360 and displays 640×360 at denominator 13 with loop restoration enabled. All 24 displayed NV12 frames, including 22 inter frames, matched dav1d byte for byte on the RTX 5070 with driver 615.78.08. Additional captures with denominators 10, 11, 12 and 15 had inter-frame differences of up to five sample levels in tested configurations. The cause of those differences remains unresolved.

AV1 frame-size changes with reference scaling (`frame_size_override_flag`) also work within one VA context. The frontend and planner accept references with different coded sizes; the backend binds each reference with its own pitch, chroma offset and allocation bounds and writes the reference width, height, stride and both scale factors into the descriptor. Temporal motion projection skips references with a different coded block grid. Persistent CDF, temporal-motion-vector and segmentation slots use an auxiliary capacity layout; when a later frame grows past it, the new allocation is populated after the preceding decode fence and the old slots are retained by queued jobs. SVT-AV1 shrink and grow fixtures (640×360 → 512×288 and 512×288 → 640×360), plus 10-bit resize, matched dav1d bit-exact on the RTX 5070 with driver 620.85.02. Temporal segmentation inheritance across differing frame sizes remains unverified.

## Film grain

The decoder computes the AV1 scaling lookup tables and autoregressive grain templates from the parsed frame parameters and the normative Gaussian sequence. It packs the initial template region into `AV1FilmGrainMemory` and submits it with `AV1_SET_FILM_GRAIN_BUF_OFFSET`. NVDEC applies the grain on the GPU. The first generated SVT-AV1 picture’s configuration and templates matched the captured NVIDIA descriptor and grain buffer. [AV1 film grain synthesis](https://aomediacodec.github.io/av1-spec/#film-grain-synthesis-process) · [NVDEC AV1 firmware structures](../open-gpu-doc/classes/video/nvdec_drv.h#L1431)

Slot 8 writes the grain-free reconstruction, and reference slots 0–6 point only at those reconstructions. When a picture signals grain, the display luma and chroma methods bind a separate KBL VRAM surface. The test harness retains that surface with its reconstruction so a later `show_existing_frame` displays the same grain-applied picture without submitting another decode.

The generated 8-bit `av1-grain.ivf` uses libaom’s film-grain test preset 1 on moving `testsrc2`. All 24 displayed NV12 frames, including six `show_existing_frame` events, matched dav1d byte for byte on the RTX 5070 with driver 615.78.08. Independent dav1d output with grain disabled also matched all 24 reconstructions byte for byte. The fixture covers luma and chroma grain and restricted-range clipping. The VA-API path additionally verifies chroma scaling from luma, combined super-resolution, tiled grain pictures and DMA-BUF exhibition of the grained display target; copied parameter sets still need a dedicated fixture.

The generated 10-bit `av1-grain-10bit.ivf` uses libaom’s film-grain test preset 2. The suite requires the overlap flag on every displayed frame, including redisplays. All 24 displayed P010 frames and their 24 grain-free reconstructions matched dav1d byte for byte on the same GPU and driver. Six displays reused retained pictures through `show_existing_frame`. The existing NVDEC grain setup and surface bindings also worked at 10 bits.

An exploratory SVT-AV1 stream with overlap enabled differed on one displayed frame. That frame also differed before grain synthesis, with 6,058 differing bytes in its grain-free reconstruction. The underlying reconstruction difference remains unresolved.

## VA-API backend

The VA-API frontend in [src/va/va/decode/av1.c](../src/va/va/decode/av1.c)
accepts `VADecPictureParameterBufferAV1` and per-tile slice parameters and
data, including tile groups submitted in either order. It validates AV1 Main
8/10-bit 4:2:0 frames, accumulates tiles into canonical raster order, and
supports super-resolution and film grain while rejecting large-scale tile and
monochrome inputs. The backend in [src/va/nvdec/av1_nvdec.c](../src/va/nvdec/av1_nvdec.c)
keeps persistent CDF, temporal motion-vector and segmentation buffers per
reconstruction in decoder auxiliary memory, while per-frame descriptor,
filter, stream and scratch buffers remain in the reusable job mapping. It
uses the same reference-binding scheme: the seven active
references, primary-reference state inheritance, temporal motion-field
projection, skip mode, segmentation, loop restoration, global motion and
multi-tile records. Blackwell uses the two-word non-incrementing address
packets; C9B0/C7B0 use one 256-byte-unit word per address.

VA-API submissions are asynchronous. The deterministic reconstruction-slot
entries, layout identity and LRU counters are chained through the decoder
state tail and committed only after the job completes and its firmware status
check passes. A per-context worker waits for the preceding job's decode fence,
writes the job's CDF read seed and persistent CDF output slot from the primary
reference or the default table, copies an inherited segmentation map or
clears the destination, then releases the NVDEC host gate. NVDEC performs the
frame probability adaptation; the host worker only stages state and does not
parse the compressed header. The worker uses the job's pinned auxiliary
allocation, so growing or changing auxiliary allocations while earlier jobs
are queued does not invalidate references. A layout change allocates a fresh
auxiliary mapping, preserving the old contents if the new job fails. Per-frame
scratch is initialized in the job-owned input workspace rather than a
decoder-global cache.

For super-resolution, the frontend takes `frame_width_minus1` as the upscaled
width, validates `superres_scale_denominator` (9–16 with `use_superres`,
otherwise 8) and derives the coded width with the AV1 formula, clamped to at
least 16. Surfaces, stored references and destination pitch use the upscaled
width; tile geometry and `current_frame.width` use the coded width. The
backend fills the super-resolution flag, denominator, upscaled width, and the
separate luma and chroma filter steps and initial phases. Each active
reference's stored width and horizontal scale factor map its upscaled width
to the current coded width. Auxiliary state and scratch geometry use the
upscaled width, and temporal motion projection skips references with a
different coded block grid.

For film grain, the frontend validates `VAFilmGrainStructAV1`, builds the
NVDEC filter configuration and packed grain templates through the shared
synthesis code in [src/common/av1_grain.c](../src/common/av1_grain.c), and sets
`enable_fgs`. When `current_display_picture` differs from `current_frame`, it
pins that surface as the display target; otherwise the planner keeps a
private grain-free reconstruction for prediction and writes the grained image
into the target's presentation. Slot 8 and references use the clean image,
while the display luma/chroma methods bind the grained output. The same
synthesis code was used by the former compatibility decoder.

All four AV1 default coefficient CDF categories are shared in
[src/common/av1_cdf.c](../src/common/av1_cdf.c). Categories 2 and 3 match the
checked-in test fixtures; categories 0 and 1 match the CPU helper in
`libvdpau_nvidia.so` 620.85.02. `show_existing_frame` remains expanded by the
client (FFmpeg) into a display of a retained surface, matching the other VA
consumers.

On Blackwell extended setup, CUVID writes byte `+0x244` and the tail between
the filter scratch and intra-top buffer from
`width_units = (upscaled_width + 127) / 128 + 1`; without super-resolution
this is the coded width. Byte `+0x244` stores that count and the tail is
`0x500 * width_units` bytes. The earlier 640-wide constants failed firmware
parsing with `error_status = 13` at 1024, 1280 and 1920 wide.
CUVID also sets `reserved12` to `0xffff` for 8- and 10-bit pictures on this
firmware. Temporal motion-field sources farther than 31 order hints from the
current picture are omitted; keeping one in the descriptor also caused
`error_status = 13` on a 1080p hidden frame.

Reference descriptor distances are computed separately in each direction.
At a 7-bit order-hint wrap, `get_relative_dist` can return `-64` in both
directions, so negating one value produces `+64` and flips `sign_bias`.
CUVID stores `frame_off = dist(current, ref)`,
`roffset = dist(ref, current)` and `sign_bias = dist(ref, current) > 0`.
Using one negated distance caused `error_status = 13` around coded frame 101
of a 1280×720 60 fps YouTube AV1 stream with loop restoration enabled. With
the separate distances, 1200 frames decoded without error; the first 180
displayed frames compared against dav1d with a peak sample delta of 4.

`tests/check-va-av1.sh` exercises both infrastructure paths through FFmpeg's
VA-API AV1 decoder and the native NV12/P010 EGL comparator. On RTX 5070 with
driver 620.85.02 it matched dav1d exactly for the 8-bit and 10-bit keyframes,
both 26-coded/24-display moving streams, segmentation, temporal segmentation
and loop restoration fixtures, plus generated 284×160, 398×258, 1024×576
8/10-bit and split-plane streams, quantizer categories 0 and 1, a 2×2 tile
grid, 10-bit small output, the checked-in 640×360 super-resolution fixture
and the checked-in 8-bit and 10-bit film-grain fixtures. A full 1920×1080
8-bit AV1 WebM decoded without error, and its first 100 displayed frames
matched dav1d in the EGL comparator. The script also generates a 10-bit P010
super-resolution stream when the hardware advertises 10-bit AV1 and libsvtav1
is available.

Manual RTX 5070 / driver 620.85.02 checks compared the VA-API output byte for
byte with dav1d for denominator 13 in 8-bit and 10-bit at 640×360, SVT-AV1
denominators 9, 10 and 15, a 2×2-tile super-resolution stream, and libaom
random-scale 8-bit and 10-bit streams whose coded width changed between 320
and 640 across references. All checked frames matched exactly. The VA-API
path also matched dav1d for libaom film-grain test vector 15 (chroma scaling
from luma) and for combined super-resolution plus film grain cases in 8- and 10-bit,
with and without a 2×2 tile grid. The grain fixtures exercised both
two-client-target output and the normal native block-linear DMA-BUF display
path; linear and cross-GPU presentation grain copies are unit-tested only.
