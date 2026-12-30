# NVDEC firmware inspection

The supplied `gsp_ga10x.bin` and `ucodes_ga10x.bin` are byte-identical to the files installed for driver 615.78.08. Despite the `ga10x` name, the outer GSP ELF has signature sections for several chip families, including `gb20x`. Its `.fwimage` contains nested images and a separate `rm.bindata.bin` region. The main GSP RM executable is a RISC-V ELF starting at file offset `0x1dd040`. [NVIDIA firmware packaging](../open-gpu-kernel-modules/nouveau/extract-firmware-nouveau.py#L589)

## External microcode archive

`ucodes_ga10x.bin` is an `NVUCODES` version 1 archive. Its 24-byte header reports 1,293 slots and fingerprint `0x2d38befecdb703a6`. The same fingerprint occurs at GSP file offset `0x10aeb30`. The 24-byte records immediately after the header match NVIDIA's published storage structure. Of those records, 205 identify populated, non-overlapping payloads with flag `0x4`. The first payload starts at `0x7a00` and the last ends at the end of the file, `0x3784e00`. [NVIDIA archive structures](../open-gpu-kernel-modules/src/nvidia/src/kernel/core/bin_data_pvt.h#L55)

The GSP copy of the storage table starts at file offset `0x19b6048` and has virtual address `0x4a93008`. It includes embedded data as well as records for the external payloads. The mapping is independently checkable by following the embedded record pointers and inflating records flagged as compressed. For example, record 66 points at `0x46445d8`, where raw DEFLATE expands `0x4d` bytes to the advertised `0x294`-byte descriptor.

| Evidence | Result |
| --- | --- |
| External archive slot 60, payload at `0x7a00`, size `0x15400` | Falcon code at payload offset `0x531f` matches 21 bytes in the Tegra194 NVDEC VP9 code region at `0x5233`. The fragment is a return and a byte-fill helper. It contains no descriptor handling. Most of the surrounding payload has high entropy. |
| External archive slot 120, payload at `0x928400`, size `0x4a2b8` | Contains a secondary table with 59 entries. Section 1 starts at relative offset `0x2d0` and disassembles as Falcon. Section 62 starts at `0x1d308` and disassembles as RISC-V. Several other archive slots have a similar structure and share helper code with known NVDEC images. |
| GSP at virtual addresses `0x109840a` and `0x1098432` | Reads `RmDisableBspLoad` and `RMForceNvdecUcodeEncryption` and stores the results in separate fields. At `0x109958c` and `0x109959c`, the startup code uses those fields to gate different indirect calls. |

The supplied archive contains NVDEC-related code, including readable code. The GSP storage accessors resolve several video candidates to archive slots. The final selection and the descriptor consumer for GB205 class CFB0 remain unverified. High entropy in an unidentified region does not establish its encoding.

## VP9 trace in the readable Tegra194 image

The local Linux firmware file `nvidia/tegra194/nvdec.bin.xz` is an independent comparison. Its container puts the Falcon image at file offset `0x200` with length `0x1b200`. The addresses below are relative to that extracted image. The payload SHA-256 is `850ae14ebf3fe24b11d070a4b6fd6e3f68e745f832a2e91dbe99fb0beb9335eb`. [Falcon disassembler documentation](https://envytools.readthedocs.io/en/latest/envydis/index.html)

| Image offset | Observed operation |
| --- | --- |
| `0x06e9` | Dispatch case 9, the VP9 application. It sets the application code range starting at `0x5000`. |
| `0x5009` → `0x121a8` | Initializes VP9 state and DMA-loads the picture setup. Later loads through the setup pointer use the offsets expected for the VP9 dimensions and filter state. |
| `0x506d` → `0x12c6e` → `0x12300` | Programs VP9 decode registers. At `0x12318`, it loads byte `0xf0` of the picture setup and extracts bits 1–4 for bit depth. |
| `0x12b90`–`0x12bf2` | Reads byte `0x40` for tile format and GOB height. Programs Falcon I/O addresses `0x1c000`, `0x5f000`, and `0x5f100` for layout and stride. |

The value written to `0x5f000` is `tileformat | (gob_height << 2) | (depth_code << 5)`, with depth codes 0, 1, and 2 for 8, 10, and 12 bits. The routine reads the tile byte at `0x40` and the filter-buffer offset at `0x44`. No read of the intervening `reserved1[2]` byte at `0x43` was identified in the traced register setup routine. The byte load at `0x4c82` belongs to a different application code range. This is evidence for the Tegra194 path and does not establish what the CFB0 decoder does with the byte. [NVDEC application IDs](../open-gpu-doc/classes/video/clc9b0.h#L38) · [VP9 picture structure](../open-gpu-doc/classes/video/nvdec_drv.h#L579)

The unpacked archive, `inventory.tsv`, extraction script, Falcon disassembly and GSP cross-references are under `build/firmware-analysis/`. The source firmware files are read-only inputs.
