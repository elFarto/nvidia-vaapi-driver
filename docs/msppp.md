# MSPPP (post-processing engine) on Kepler

Status: **working from userspace on a GeForce GTX 760 (GK104, arch `0xe0`) under
the R470 blob driver (470.256.02).** This document records how the MSPPP engine
is driven, the exact method sequence, the blockers, and the output formats. A
full sweep of the `0x700` low 16 bits plus follow-up separate-field and
unique-tile runs shows they form a packed layout descriptor with **eight full
valid layouts**, split by bit 4 into combined-field and separate-field modes.
With `S = 100` and bit 4 cleared (`0x1400`), MSPPP writes progressive woven NV12
in Kepler's native 64×16 block-linear layout (`0x03000000004fe011`), which EGL
imports directly. The `S = 000` combined layout (`0x1000`) remains pitch-linear
for linear destinations. See *Output format*.

All addresses, strides and offsets below were validated against live hardware, not
just against nouveau. Where nouveau and the blob driver agree, that is noted.

## What MSPPP is

MSPPP ("multi-stream post-processing pipeline") is the **third** video engine on
Kepler, alongside the two the repo already drives:

| Engine | Class | RM engine type | Role |
|---|---|---|---|
| MSVLD | `0x95b1` | `0x13` (BSP) | bitstream parse |
| MSPDEC | `0x95b2` | `0x1e` (VP) | reconstruction into a tiled reference |
| **MSPPP** | **`0x90b3`** | **`0x20` (PPP)** | **post-process / reformat the reference into a final surface** |

`0x90b3` = `GF100_MSPPP`. On the test GPU RM reports the class in its class list
and `0x20` (`NV2080_ENGINE_TYPE_PPP`, from `cl2080_notification.h`) in its engine
list. Note the engine-type value is `0x20`, **not** `0x1d`; `0x1d` is absent from
the engine list.

MSPPP is created as a **child object of an `A06F` (`0xa06f`) GPFIFO channel**, the
same relationship the repo's MSPDEC reconstruction channel already uses:

1. Allocate the `A06F` channel with `engineType = 0x20` in the channel params and
   `NVA06F_CTRL_CMD_BIND { engineType = 0x20 }`.
2. Allocate class `0x90b3` with **NULL parameters** as a child of the channel.
3. `NV906F_CTRL_GET_CLASS_ENGINEID` on the new object returns `0x90b3`; that value
   is what `SET_OBJECT` consumes.

## The method sequence

Strides are in **macroblock (16-pixel) units**; buffer addresses are in
**256-byte units** (i.e. `va >> 8`). This matches nouveau `nvc0_video_ppp.c`
exactly.

### One-time engine init (per channel/subchannel)

```
SET_OBJECT          (method 0x000) = classEngineID        /* 0x90b3 */
SET_APPLICATION_ID  (method 0x200) = 3                    /* <-- REQUIRED, see below */
SET_WATCHDOG_TIMER  (method 0x204) = 0x0effffff           /* or 0; blob trace uses a large value */
```

### Per-picture

```
0x700 (1 dword)  = (stride_out << 24) | (stride_out << 16) | codec
0x704 (1 dword)  = (stride_in  << 24) | (stride_in  << 16) | (dec_h << 8) | dec_w
0x708 (4 dw)     = in0, in1, in2, in3          /* input plane addresses, 256B units */
0x718 (4 dw)     = out0, out1, out2, out3      /* output plane addresses, 256B units */
0x734 (2 dw)     = comm_seq, ppp_caps          /* ppp_caps = 0x10 */
0x240 (3 dw)     = sem_hi, sem_lo, seq         /* NVC9B0_SEMAPHORE_A, release-on-execute */
0x300 (1 dword)  = execute                     /* NVC9B0_EXECUTE, value 1 */
```

`codec` (the low field of `0x700`): H.264 `0x1413`, VC-1 `0x1412`,
MPEG-1/2 `0x1410 | mpeg2` in nouveau's separate-field form.
`stride_out = stride_in = dec_w = (W+15)/16`, `dec_h = (H+15)/16`.
**Note:** the `0x14xx` ids encode bit 4 = 1 and `S = 100` (separate-field
64×16 block layout); clearing bit 4 gives `0x1400` and writes one progressive
woven surface in the same block-linear layout. The low codec nibble itself is
inert on MSPPP. See *Output format*.

The `0x240` semaphore is released by the engine when the picture completes, so it
is a clean completion signal (nouveau uses the same method as its debug fence).

These observations cover the plain weave path. [VC-1 range mapping](vc1-nvdec.md#va-api-on-gtx-760)
uses application 2 and method `0x500` to scale samples during the weave.

### The blocker: `SET_APPLICATION_ID` (0x200) = 3

Without `SET_APPLICATION_ID = 3` the engine **silently does nothing**: it consumes
every method without faulting, never writes a pixel, and never releases the
`0x240` semaphore. The channel stays healthy (a follow-up host semaphore still
releases), and the error notifier shows no fault. This is what made the engine
look "alive but inert" for a long time.

nouveau sends this once at decoder creation:

```c
BEGIN_NVC0(push[2], SUBC_PPP(0x200), 2);
PUSH_DATA (push[2], ppp_codec);   /* ppp_codec = 3 */
PUSH_DATA (push[2], timeout);     /* 0 */
```

`0x200` is `NVC9B0_SET_APPLICATION_ID` and `0x204` is
`NVC9B0_SET_WATCHDOG_TIMER` — the two dwords nouveau writes are exactly the
application-id and watchdog methods. The value `3` is the PPP engine's
application id (independent of the per-picture `codec` field in `0x700`). Adding
this single method was the difference between "no output" and "correct output".

## Geometry and addressing (tile16×16 input)

For a `W×H` picture, in 256-byte units:

```
mb_w   = (W + 15) / 16
y2     = ((H + 31) / 32) * mb_w          /* one Y field */
cbcr   = 2 * y2
cbcr2  = cbcr + mb_w * (((H + 63) & ~63) >> 6)
```

Input size = `(2*(cbcr2 - cbcr) + cbcr) << 8`; one Y field = `y2 << 8`; one CbCr
field = `(cbcr2 - cbcr) << 8`.

The four input addresses are the four plane bases of the decoder's tile16×16
output:

```
in0 = base            /* Y  (even field)   */
in1 = base + y2       /* Y  (odd field)    */
in2 = base + cbcr     /* CbCr (even)       */
in3 = base + cbcr2    /* CbCr (odd)        */
```

For 640×360 this gives `y2 = 0x1e0`, `cbcr = 0x3c0`, `cbcr2 = 0x4b0`, i.e. byte
offsets `Y@0`, `Y-odd@0x1e000`, `UV@0x3c000`, `UV-odd@+0xf000` — **identical to
the MSPDEC output plane bases already documented in `rm-portability.md`**. So
MSPPP consumes the MSPDEC reference surface directly, with no reformat in between;
the offsets are plain 256-byte-unit additions onto the surface VA.

For separate-field output (`bit 4 = 1`), the four output addresses are the Y
and CbCr destination bases plus their second-field halves:

```
out0 = Y_base                 out1 = Y_base  + y_field
out2 = C_base                 out3 = C_base  + c_field
```

For combined progressive output (`bit 4 = 0`) `out0` and `out2` are the frame
bases. Nouveau writes the same base into `out1` and `out3` for progressive
targets; the driver does the same for block-linear output while retaining the
half-plane addresses for pitch-linear output.

## Output format: the `0x700` low field is a packed layout descriptor

The low 16 bits of the `0x700` low field (`codec`) are not independent flags and
not a codec selector. A full 4096-point sweep (`0x0000..0xfff0`, step `0x10`)
followed by separate-field and unique-valued-tile runs show they behave as a
**packed format descriptor** with eight full valid layouts. The documented low
codec nibble `bits[3:0]` is inert on MSPPP: all 16 values give byte-identical Y
and CbCr output in every layout family.

### Bit model (verified on GK104)

- **bit 15 (`0x8000`)**: global kill. Set → nothing written / channel dies,
  regardless of everything else.
- **bit 12 (`0x1000`)**: global enable. Clear → nothing written. (`0x0000`
  appeared to be an alias for the separate-field 64×16 block layout in the
  sweep, but `../tests/msppp_probe.c` resolves `--low700 0` back to the default codec
  `0x1413`, so that alias is unconfirmed for a raw `0x0000` write.)
- **bits 10, 9, 8 (`S`)**: 3-bit layout selector; the resulting layout depends
  on bit 4 (table below).
- **bit 4 (`0x0010`)**: codec-class / field-mode switch.
  - `bit 4 = 1` with `bits 5..7 = 0` (old `[7:4] = 1` nibble): valid class;
    output holds **two separate 640-wide field planes** at offsets `0` and
    `y_field` (the odd field goes to `out1`, as originally assumed).
  - `bit 4 = 0`: `bits 5..7` are ignored; output is a **single combined
    progressive surface containing both fields**, with the internal order
    selected by `S` (`S = 100` gives block-linear; `S = 000` gives
    pitch-linear).
  - `bit 4 = 1` with any of `bits 5..7` set: invalid-codec path — small partial
    write or nothing (see below).
- **bit 13 (`0x2000`)**: luma is written correctly but chroma is left untouched
  and completion hangs (channel DEAD-or-STUCK). Harmful.
- **bits 11 and 14 (`0x0800`, `0x4000`)**: don't-care for every valid layout and
  every partial-write type; only participate in the invalid-codec gate.
- **bits 5..7 (`0x0020..0x0080`)**: ignored when `bit 4 = 0`; must be 0 when
  `bit 4 = 1` for a full layout; when `bit 4 = 1` and nonzero they select a
  non-separable partial-write/no-write lookup together with bits 11/13/14 and
  `S`. These are error paths, not useful formats.

### The eight full layouts

The separate-field layouts write up to `ceil(H/32)*16 - 8` rows per field
(184 rows at H=360, 120 at H=240) and leave the rest of the allocation
untouched; the edge rule was confirmed for every family. The combined
`0x1400` layout writes progressive rows through the 16-row block containing
`H` (368 rows at H=360), leaving later block rows untouched. Within each
field/plane there is **no tile-row, tile-column or field-row permutation**:
input tile `(tr, tc)` maps to output position `(tr, tc)`.

| `S` (`b10 b9 b8`) | `bit 4 = 0` (combined surface, bits 5-7 ignored) | `bit 4 = 1` (separate field planes) |
|---|---|---|
| `000`, `001` | pitch-linear, 640-byte pitch, fields woven by line: line `2*r` = field 0 row `r`, line `2*r+1` = field 1 row `r` (`0x1000`) | pitch-linear, 640-byte pitch, fields at `0` and `y_field` (`0x1010`) |
| `010` | tiled 32×8, combined within each tile row: left 16 px field 0, right 16 px field 1 (`0x1200`) | tiled 16×16, separate fields (`0x1210`) |
| `011` | 128×8 blocks of 4×4 **32×2** subtiles, combined 16+16 px within each subtile row (`0x1300`) | 64×16 blocks of 4×4 **16×4** subtiles, separate fields (`0x1310`) |
| `100` | progressive NV12 in 64×16 row-major block-linear blocks: line `2*r` = field 0 row `r`, line `2*r+1` = field 1 row `r` (`0x1400`) | separate-field 64×16 row-major block-linear planes at offsets `0` and `y_field` (`0x1410`, alias of `0x1413`) |
| `101`, `110`, `111` | invalid override: first 16 bytes only | first 16 bytes only |

Notes:

- `bit 10` alone does **not** select the block layout; `S` is the selector.
  `bit 10 = 1` with either bit 8 or bit 9 set is an invalid override writing only
  the first 16 bytes (`0x40..0x4f`), independent of bit 4, bits 5-7 and bits
  11/13/14. That is why earlier spot checks saw bit 10 behave inconsistently.
- For `S = 100`, both bit-4 modes use the same 64×16 block geometry. Bit 4 = 0
  weaves the two fields line by line into one surface; bit 4 = 1 writes two
  separate field planes. Some earlier notes described the combined layout as
  “128×8” by grouping consecutive field rows as a wider row; the actual block
  geometry is 64 bytes wide by 16 rows.
- The destination `_FORMAT` allocation attribute (`PITCH`, `SWIZZLED`,
  `BLOCK_LINEAR`) does not change the bytes.

### Pitch-linear (`S = 000/001`) — proven

The [VA-API tests](va-api-design.md#ffmpeg-hardware-check) also verified
`0x1000` on real 640×360 progressive MPEG-2 pictures with a **704-byte
pitch**. Set the MSPDEC picture width to 40 macroblocks, the luma and
chroma pitches to 704 bytes and the field offsets using that pitch.
Program both high bytes of `0x700` and `0x704` and the low width byte
of `0x704` to 44. The height byte stays 23. Changing only the high
bytes of `0x700` left a 640-byte pitch. Widening MSPPP alone with
640-byte reconstruction produced the first mismatch at luma row 32.

The 704×448 presentation allocation places UV at byte 315392 (704 × 448).
The private reconstruction places UV at byte 270336 (704 × 384) for
the same picture. Use the two allocations' own offsets. The padding
outside the visible image was excluded from the comparison.

`bit 4 = 0` (`0x1000`): one **640-byte-pitch** frame with the fields woven on
alternating lines. Line `2*r` is even-field row `r`, line `2*r+1` is odd-field
row `r`; the same parity rule applies to chroma. This is byte-identical to a
normal interlaced NV12 frame layout, not a 1280-pixel-wide image (the earlier
"pitch 1280" description was a grouping artefact).

`bit 4 = 1` (`0x1010`): 640-byte-pitch, with field 0 and field 1 as separate
planes at offsets `0` and `y_field` (`122880` at 640×360), each 184 rows.

### Tile and block layouts — proven

Every tile/block layout matches an explicit address formula byte-for-byte for
both fields, verified with separate per-field values and unique-valued tiles.
For `S = 100`, `bit 4 = 0` (`0x1400`) is progressive woven NV12 in Kepler's
64-byte-wide, 16-row block-linear layout. For pixel `(x, y)` in a plane with
byte pitch `P`, its byte offset is

```
(y / 16) * 16 * P + (x / 64) * 1024 + (y % 16) * 64 + (x % 64)
```

with display row `y = 2*r` from field 0 row `r` and `y = 2*r+1` from field 1
row `r`. This is the layout described by NVIDIA's Kepler/Fermi block-linear
modifier with `kind = 0xfe`, `generation = 0`, `sector layout = 1` and
`height = 1` (two GOBs per block): `0x03000000004fe011`. `bit 4 = 1` (`0x1410`)
uses the same 64×16 block layout separately for each field plane. The earlier
statement that `0x1410` did not match KBL compared it against a later-generation
intra-GOB layout instead of Kepler's 64×16 block layout.

**Chroma layout.** Chroma follows the same field placement and tile/block
formula as luma. The Cb/Cr byte order *inside* a 256-byte chroma tile is still
unresolved because the probe fills chroma with a constant per field/tile.

### Invalid-codec partial writes

With `bit 4 = 1` and bits 5..7 nonzero, only a prefix is written or nothing at
all. The partial-write shape is chosen by `S` (first 128/64/256 bytes etc.), while
whether a write occurs at all is a high-entropy non-separable lookup on
`x = bits 5..7` and `y = bits 11,13,14` for each `S`. These look like firmware
fault/early-exit paths rather than intended formats; the never-write masks
should be re-checked for repeatability before being treated as semantics.

### EGL / DMA-BUF interoperability

On the GTX 760, the `S = 100`, `bit 4 = 0` layout (`0x1400`) matches the native
NVIDIA block-linear NV12 modifier `0x03000000004fe011`
(`DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, 1)`). The DRM device
reports generic page kind `0xfe`, page-kind generation 0 and sector layout 1;
NVKMS imports the allocation with `pitchInBlocks = width / 64` and
`log2GobsPerBlock.y = 1`. EGL samples the exported surface directly.

This was verified on the GTX 760 with the VA-API EGL checks: all MPEG-2
fixtures (normal, padded and mixed surface sizes), MPEG-4 fixtures, the full
H.264 suite including PAFF/MBAFF and both field orders, and VC-1 including
range-mapped streams matched their software references using modifier
`0x03000000004fe011`. The pitch-linear `S = 000` combined layout (`0x1000`)
remains directly importable as `LINEAR`; the driver uses it for other-GPU and
foreign destinations. The `bit 4 = 1` layouts place the two fields at separate
offsets (`0` and `y_field`) and cannot describe one progressive NV12 plane.

### Selector location

The layout selector lives in the low 16 bits of `0x700`; overriding `dec_w`/
`stride_in` in `0x704`, the `stride_out` copies in `0x700`, or `ppp_caps`
(`0x734`) does not change the output format. The other methods (`0x704`,
`0x734`, execute flag, application id, watchdog) are still largely unexplored
and are the more likely place for scaling, deinterlacing or colour-space
options.

## What the blob driver does for a linear copy (not MSPPP)

Tracing `cuvidMapVideoFrame64` — the CUVID entry that forces a pitch-linear/host
copy — on the GTX 760 shows the decode path is **MSVLD + MSPDEC only**: MSPPP
receives just its four init messages, never a per-picture execute. The tiled →
linear conversion is done by a **CUDA kernel**: host `libnvcuvid` launches a
kernel resolved via `cuModuleGetFunction` named `ConvertNV24toNV12` (see
`mpeg2-nvdec.md` / `av1-nvdec.md`). NVIDIA's own "copy to linear" path therefore
does not use the MSPPP engine; it de-tiles in a compute kernel.

That leaves two viable routes for this driver:

- **MSPPP reformat** (proven above): GPU-only, no CUDA context required. It
  writes progressive block-linear NV12 with `0x1400` for same-GPU NVIDIA
  presentation, or pitch-linear NV12 with `0x1000` for linear destinations; or
- replicate the blob driver's **CUDA de-tile kernel**, which needs a CUDA context
  and a kernel matching the exact tile layout.

## Subchannel

`SET_OBJECT` and all per-picture methods must target the **same** subchannel, but
which subchannel is not fixed by hardware: subchannels **1–4 all worked**
(identical results on 2 and 4). Subchannels 0 is the host/semaphore subchannel
used for the channel-alive probe; 5–7 terminate the channel. The repo's
`SUBCH_KEPLER_VIDEO = 4` is therefore valid, and nouveau's Kepler choice of `2`
is equally valid — they are just different indices into the same channel.

## Error notifier is not a fault signal here

The error-notifier buffer picks up writes during ordinary channel operation (the
same three-word pattern appears in both successful and inert runs, e.g.
`16ffa600 18f169aa 00000010`). These are **not** faults. In particular the
"engine bound but inert" state (missing `SET_APPLICATION_ID`) produces **no**
notifier fault, so the notifier cannot be used to diagnose it. Diagnose by
whether the `0x240` semaphore releases and whether the destination surfaces change.

## Reproducing

A self-contained probe lives at `../tests/msppp_probe.c` and uses the driver RM library. It allocates the channel/objects above, fills a tile16×16
input, runs one MSPPP picture, waits on the `0x240` semaphore, and dumps the
de-tiled outputs. The `output/` directory holds the sweep corpus used to derive
the layout model above (`test_pixelramp_*`, `test_sep_field_*`,
`test_tile_uniq_*`, each with `.y` and `.cbcr`; `results.txt` has the checksums).
Build and run:

```sh
meson compile -C build msppp_probe
./build/msppp_probe --subch 2 --dump /tmp/ppp  # 640x360, H.264 codec id, VRAM input
```

Useful flags: `--codec {h264,vc1,mpeg2}`, `--caps N`, `--execute N`,
`--subch N`, `--nowatchdog`, `--sysmem-in`, `--width N --height N`, `--dump PATH`,
`--nv12out PATH` (one NV12-ordered file: Y resource — even then odd field —
followed by the CbCr resource),
`--low700 N` (override the `0x700` low field; note `0` falls back to the default
codec, so use an explicit value such as `0x1400` for progressive block-linear
NV12, `0x1410` for separate-field 64×16 blocks, or `0x1000`/`0x1010` for the
combined/separate pitch-linear layouts), `--out-format N` (0=pitch,
1=swizzled, 2=block-linear), `--sysmem-out`,
`--stride-out N`, `--decw N`, `--uniq` (unique per-tile values everywhere:
odd-field Y offset by 128, both chroma fields on the same scheme as their luma
counterparts).
A successful
run prints `semaphore released after execute=1` and non-`0xcc` output statistics.
`--width 256 --height 240 --uniq` makes every tile of both fields uniquely
valued — the cleanest way to resolve output layouts.

## Open items

- **All-zero exception.** Confirm with a raw `0x700` low-field write (not
  `--low700 0`, which falls back to the default codec) whether `0x0000` aliases
  the 64×16 block layout or is truly never-written. If never-written, bit 12 is
  a strict enable and the exception disappears.
- **Invalid-codec repeatability.** Re-run `bit 4 = 1`, bits 5..7 nonzero cases
  (e.g. `0x1030`, `0x1830`, `0x1230`, `0x1430`) several times with a clean
  channel to see whether the partial/never-write masks are stable or timing-
  dependent fault paths.
- **Geometry independence.** The 8-family model was established at fixed
  geometry; sweep the family bases at other widths/heights (`256×240`, `320×240`, `640×360`,
  a height with `H % 32 == 0`) and with `stride_out != mb_w` to distinguish a
  fixed format id from encoded dimensions.
- **Edge rule completeness.** `ceil(H/32)*16 - 8` rows per field was observed for
  H = 360 and 240 (partial final macroblock rows); `H % 32 == 0` and other
  remainders are untested. Combined `0x1400` writes through the 16-row block
  containing H (368 rows at H=360).
- **Chroma layout.** Full-frame EGL comparisons verify NV12 CbCr placement and
  ordering for the `0x1400` block-linear output. The synthetic probe still
  fills chroma with constants, so its interior tile pattern was not separately
  decoded; that detail is not needed for NV12 presentation.
- **Other methods.** `0x704` (`dec_w`/`dec_h`/`stride_in`), `0x734`
  (`comm_seq`, `ppp_caps`), the execute flag bits, application id and watchdog
  are essentially unexplored outside what is required for a basic picture.
  Scaling, interlace/deinterlace or colour-space controls are more likely there
  than in the `0x700` low bits.
- **Real decoder integration.** Chaining MSPDEC → MSPPP on live VA-API decodes
  is verified on the GTX 760 for MPEG-2, MPEG-4 Part 2, H.264 and VC-1 using
  `0x1400` with the same-GPU block-linear modifier. Other GPUs still use the
  pitch-linear `0x1000` path. The R470 blob trace shows only MSPPP *init*
  messages, never a per-picture execute, and its linear copy uses a CUDA kernel
  rather than MSPPP.