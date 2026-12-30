# RM and NVDEC tracing

The `rmtrace.so`/`rmtrace-cuvid.so` preload modules record NVIDIA RM ioctls
and NVDEC submissions from CUVID or VDPAU clients. `trace-nvdec` (kept under
its old `trace-vdpau` launcher name as well) runs FFmpeg or mpv headlessly
against generated clips and bundles the capture logs with a GPU inventory.
The former `nvdec_compat` compatibility tester and its direct decode report
have been removed; the Meson compatibility and regression suites cover decoding now.

From the repository root on Linux x86-64, fetch the NVIDIA headers and build
with Meson 1.3 or later, Ninja, a GNU C23-capable compiler, and libva and libdrm
development headers. The optional VDPAU tracer needs libvdpau and X11
headers. FFmpeg with CUDA/NVDEC or mpv is needed at trace time.

```sh
./fetch-nvidia.sh
meson setup build
meson compile -C build va trace-nvdec
meson test -C build --print-errorlogs
```

Run `meson setup` once per build directory. The commands above produce
`nvidia_drv_video.so`, `rmtrace-info`, `rmtrace-cuvid.so` and `trace-nvdec`.
When X11 and VDPAU development packages are available, Meson also builds
the optional `rmtrace.so` VDPAU tracer. Building `mpeg1_vdpau_ref` also requires
the GStreamer codec parser development files. Use
`-Dvdpau=disabled` to omit those tools.

[`fetch-nvidia.sh`](../fetch-nvidia.sh) clones the latest commit from each default branch into `open-gpu-doc` and `open-gpu-kernel-modules` in the repository root. It skips existing directories containing the expected headers. To use checkouts elsewhere, skip the script and pass their paths at setup time.

```sh
meson setup build -Dopen_gpu_doc=/path/to/open-gpu-doc -Dopen_gpu_kernel_modules=/path/to/open-gpu-kernel-modules
```

The build reads DRM ioctl definitions from `kernel-open/nvidia-drm` and NVKMS
layouts from `src/nvidia-modeset` in the selected kernel module checkout. The
[DRM header selector](../src/va/drm/nv_drm.h) handles both
`nv_drm_common_ioctl.h` and the older `nvidia-drm-ioctl.h`.

## Capture NVDEC traces

The default launcher uses NVDEC for every codec and works on Wayland or
without a display server. It needs x86-64 glibc, the NVIDIA CUDA and CUVID
driver libraries, and an NVDEC-capable FFmpeg or mpv. The capture runs
independently of the [direct decoder profile selection](rm-portability.md#profile-selection). Use `--minor N`
to select the same Linux GPU minor for both the report and NVDEC tracing.
By default, each video is traced once per GPU in the report.

The [CUDA probe](../src/trace/cuda_devices.py) runs in the client environment,
including any `CUDA_VISIBLE_DEVICES` or `CUDA_DEVICE_ORDER` settings. Its
`cuda-devices.txt` lists visible ordinals and PCI addresses. The launcher
matches each reported PCI address to a unique CUDA ordinal and passes it
to FFmpeg via `-hwaccel_device` or mpv via `--cuda-decode-device`. It
skips missing or ambiguous targets, keeps tracing other GPUs and returns
an incomplete batch. Selecting a hidden GPU never falls back to CUDA 0.

For independent verification, the report records the RM device instance
from `GPU_GET_ID_INFO_V2`. The [submission tracker](../src/trace/submission.c)
follows the decoder's FIFO and optional channel group back to the client's
`NV01_DEVICE_0` allocation. Every recorded submission must identify the
same expected instance. Check `minor`, `pci`, `rm-instance`, `cuda` and
`gpu-verified` in each capture result. Missing or mixed identities and
mismatches produce `INCOMPLETE`, with the observed instances logged.

```sh
# Automatic generation and capture with a unique archive name
meson compile -C build trace-compat
# Reuse the prepared inputs and choose the archive name
./build/trace-nvdec -o traces.tar.gz
# Just the requested inputs
./build/trace-nvdec --frames 8 -o short.tar.gz build/tests/fixtures/mpeg2-ipb.ts build/tests/fixtures/hevc-ip.hevc
# Alternative headless client
./build/trace-nvdec --client mpv --samples /path/to/videos -o mpv.tar.gz
tar -xOzf traces.tar.gz report.txt capture.txt
```

With no explicit files the launcher reads `build/tests/fixtures/compat.txt`.
Only `--samples DIR` scans the directory by suffix, excluding sidecars and
the retired `mpeg1-ipb.ts` fixture.
It does not recurse. Explicit local files can have other extensions.
Each capture starts a fresh process with the tracer preloaded. Defaults
are 16 output frames and a 60-second timeout per trace client. Adjust with
`--frames` and `--timeout`. Reordering, hidden pictures and client buffering
can cause the number of decoded pictures to exceed the output frame limit.

FFmpeg requests CUDA frames with `-hwaccel cuda -hwaccel_output_format cuda`
and sends them to the null muxer with `-pix_fmt +cuda`, avoiding pixel
readback. mpv uses `--hwdec=nvdec-copy --vo=null` with software fallback
disabled. This copies decoded output to host memory for mpv without
creating a graphics context. Both clients use the [CUVID hook](../src/trace/cuvid.c)
to snapshot the NVDEC ring after each `cuvidDecodePicture`.

The old launcher name `trace-vdpau` also defaults to NVDEC. For a comparison
on X11, use `--backend vdpau` with a supported input and the optional
VDPAU tracer. This backend runs once per video on the GPU selected by
`DISPLAY`. With `--minor` its submissions must match that GPU minor.
Otherwise the observed instance must match exactly one reported GPU.
VDPAU has no VP8 profile.

The launcher runs `rmtrace-info` once to list the NVIDIA cards, their PCI
addresses and RM device instances. It records the loaded driver version and
the Git revisions used to build the tracer. `--report-timeout` bounds the
inventory command (1200 seconds by default). The archive saves its output as
`report.txt`. The old `--info-only`, `--full-report` and `--test-timeout`
options are still accepted but ignored; the direct compatibility report they
selected has been removed.

The top-level `capture.txt` records the report exit status and maps numbered
directories to filenames and results. Each attempted capture contains `rmtrace.log`,
`nvdec.log`, `client.log` (client output) and its own `capture.txt`. The
script refuses to overwrite existing archives. It returns nonzero for
a failed report or any incomplete capture and keeps the archive. A client
failure, timeout, empty RM log or absence of pushbuffers or readable picture
setups makes that input incomplete. PASS confirms capture, not pixel accuracy.

On the RTX 5070 with driver 615.78.08, both clients captured all 26
fixtures with `DISPLAY` and `WAYLAND_DISPLAY` unset.

Review the archive before sharing. It excludes the input files, but logs
can contain paths, process addresses, compressed video data and bytes adjacent
to firmware descriptors.

`nvdec.log` contains GPFIFO entries' command words in hexadecimal and picture setup bytes resolved from `SET_DRV_PIC_SETUP_OFFSET`. Each entry identifies the render call, RM client, channel, decoder, ring slot, and GPU address. Capture follows RM mappings and snapshots the NVDEC ring after the VDPAU render or CUVID decode call. It uses the known MPEG-2 or VP8 struct length, or a bounded read ending at the slice-table address or mapping limit for other formats. The log identifies the sizing rule. Setup bytes captured with a mapping window can include adjacent data.

This is a render-time snapshot. GPU-only mappings, unfamiliar channel or packet layouts, overwritten ring entries, and stores after the last callback can limit coverage. The tracer follows USERD PUT when readable and otherwise records changed GPFIFO entries. The fallback can miss identical entries reused after ring wrap. Capture is capped at 256 submissions per process, or 768 for split video engines. The archive records inaccessible setup addresses when they can be identified. Direct doorbell stores are outside the snapshot. To enable the same capture when preloading another VDPAU client, set `RMTRACE_NVDEC` to the output log path alongside `RMTRACE_OUT`.

### GTX 760 trace on R470

After building and generating the samples, collect the six inputs that
FFmpeg decoded on the GTX 760 in [issue 3](https://github.com/elFarto/nvdec-compat/issues/3).

```sh
meson compile -C build compat-samples fixture-mpeg2-ip fixture-mpeg4-ip
./build/trace-nvdec --info-only -o gtx760-kepler.tar.gz \
  build/tests/fixtures/h264-ip.h264 build/tests/fixtures/mpeg2-ip.ts \
  build/tests/fixtures/mpeg2-ipb.ts build/tests/fixtures/mpeg4-ip.m4v \
  build/tests/fixtures/mpeg4-ipb.m4v build/tests/fixtures/vc1-ip.vc1
```

`--info-only` is accepted as a legacy no-op; GPU identification and all six
FFmpeg runs are always included. Share the archive even if a capture is
incomplete.

The [R470 trace](../src/trace/submission.c) follows three A06F channels.
Each setup dump is a window of up to 1 KiB,
limited by the readable mapping. It may include adjacent data.

| Engine | Class | Capture |
|---|---|---|
| [MSVLD](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_video_bsp.c) | 0x95b1 | Bitstream commands and codec-specific picture parameters (below) |
| [MSPDEC](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_video_vp.c) | 0x95b2 | Reconstruction commands and picture parameters at method 0x710 |
| [MSPPP](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_video_ppp.c) | 0x90b3 | Post-processing channel commands, without dumping pixels |

On all six inputs in the [second GTX 760 report](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7703039499),
the tracer found the three rings but could not read them. For tracked RM
mappings, it now retries failed or partial `process_vm_readv` reads through
a private pipe. This lets the kernel copy readable device memory without
pinning its pages. The log records the read method for each ring, pushbuffer
and setup. `no-gpu-map` means the tracer could not resolve the GPU address.
`no-cpu-map` means it found the allocation but lacks a CPU mapping for that range.

The [third GTX 760 report](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7703664147)
confirmed pipe reads for all six fixtures. All 89 MSVLD picture submissions
selected a codec at method `0x200` and programmed a mapped address one
256-byte unit below the address at `0x704`. The method carrying that address
varied by codec.

| Codec | Selector | MSVLD setup method | Pictures |
|---|---|---|---:|
| H.264 | 3 | `0x400` | 12 |
| VC-1 | 2 | `0x500` | 12 |
| MPEG-2 | 1 | `0x600` | 37 |
| MPEG-4 Part 2 | 4 | `0xe00` | 28 |

The [fourth GTX 760 report](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7704032515)
on driver `470.256.02` with build `9b4f8d3` captured all six supported
fixtures. Every one of the 89 picture submissions had a readable 1 KiB
window at both the codec-specific MSVLD address and the MSPDEC address
(178 dumps). The two stages had matching render numbers. The
remaining 20 fixtures were AV1, HEVC, VP8 and VP9. FFmpeg reported
`format supported: no` for each of them.

For MPEG-2 and MPEG-4 Part 2 the first two little-endian 16-bit values
at the MSVLD address were 640 and 368, consistent with a 640×360 picture
padded to macroblocks. For VC-1 they were 320 and 240. The MPEG-2 MSPDEC
window started with 40 and 23, the same padded dimensions in macroblocks.
The first 256 bytes of each MSPDEC dump matched the corresponding bytes
from build `1fc4913` across all 89 pictures. Some later bytes differed.
The 1 KiB dump length should not be taken as the descriptor size.

Each fixture included four MSPPP initialization submissions without a
per-picture MSPPP execute. A nonzero MSPPP count alone does not establish
that the driver post-processed any frames.

The tracer checks for delayed submissions after `cuvidMapVideoFrame64`
(`callback=map`). For a split-engine capture to pass, `capture.txt` must
show pushbuffers from all three engines and readable setups from both
MSVLD and MSPDEC. The [GK104 VA-API backends](../src/va/nvdec/mspdec.c)
implement the split MSVLD/MSPDEC/MSPPP path for MPEG-2, H.264, MPEG-4 Part 2
and VC-1. Run the Meson regression suite for hardware checks.



## Test fixtures

`trace-compat` builds the eight compressed inputs without generating any pixel
references. `compat-samples` can prepare them separately. The archive includes
input SHA-256 hashes in `capture.txt`. Use `VC1_FATE_SAMPLE` to supply a local
copy of the checksum-pinned FFmpeg FATE stream `SA00050.vc1`. The optional
`vdpau-references` target requires a working VDPAU display.
[VC-1 sample details](vc1-nvdec.md)

IVF stores compressed AV1, VP8 and VP9 packets and their timestamps. The
generated `.ts`, `.h264`, `.hevc`, `.vc1`, `.m4v` and `.ivf` streams and the
`.raw`, `.nv12`, `.p010` and `.p012` pixel references are ignored by Git.
The only files tracked under `samples/compat` are `av1-key.cdf` and
`av1-default-q3.cdf`, 12 KiB each. They contain packed NVDEC default entropy
tables for quantizer categories 2 and 3. [AV1 firmware and seed notes](av1-nvdec.md)

The generated fixtures feed the [VA hardware suites](testing-infrastructure.md)
and the [playback tests](va-playback.md). See the
[codec feature coverage matrix](nvdec-codec-coverage.md) for the current
driver coverage and remaining fixture gaps.

## Source layout

The batch launcher, inventory helper and preload modules live in
[`src/trace`](../src/trace). `rmtrace-info` reports card identity, the RM device instance from
`GPU_GET_ID_INFO_V2` and all supported RM classes; the [submission tracker](../src/trace/submission.c)
follows the decoder FIFO and channel group to verify that identity.
`tests/trace_kepler.c` exercises the R470 layout decoding without a GPU.
The MPEG-2 transport parser shared by tests and `mpeg1_vdpau_ref` lives in
[`tests/mpeg2_ts.c`](../tests/mpeg2_ts.c).
