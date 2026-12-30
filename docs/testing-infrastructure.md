# Testing the VA driver

Meson builds the selected inputs, registers tests and collects results.
The normal build runs host tests only. For a separate hardware build, use
the following commands from the repository root after fetching the NVIDIA headers.

```sh
b=build/gpu
meson setup "$b" -Dtest_groups=fixture,compat,regression,rm -Dtest_routes=auto@128
meson test -C "$b" --list
meson test -C "$b" --suite compat --print-errorlogs
meson test -C "$b" --suite regression-vp9
meson test -C "$b" regression-vp9-intra-only-reference-384x216-pending --repeat 5
```

Change an existing build with `meson setup --reconfigure "$b" -Dtest_groups=...`.
Plain `meson test` runs all registered suites. Avoid `--no-rebuild` when
fixtures are missing or have changed.

| Suite | Selection | Evidence |
| --- | --- | --- |
| unit | Always | Host driver internals, bitstreams, ABI, tracing and runner behaviour |
| legacy | test_groups | Original client regressions including AV1, VP9 readback, H.264 and DMA-BUF lifetime. Set RENDER_NODE for a non-default device. |
| fixture | test_groups | MPEG-2 TS parser and frontend with generated I/P and I/P/B inputs |
| compat | test_groups | One short stream per codec family through FFmpeg VA on the local driver |
| regression | test_groups | Pixel comparisons, metadata, import/export, recovery and specialised codec tools |
| playback | playback_apps | [Application playback and VA submission checks](va-playback.md) |
| rm | test_groups | RM smoke on enumerated cards and DMA copy on the selected GPU |
| fault | test_groups | **Deliberately stalls a real NVDEC channel** to check timeout cleanup. Enable separately. |

Hardware tests run serially. Meson reports failures, timeouts and skips in
`meson-logs/testlog.txt` and also produces JSON and JUnit logs. Check
individual logs for optional subcases in the grouped codec checks, including
field metadata, high-depth profiles, vendor references and NVENC. A group
pass does not guarantee that every optional subcase ran.

## Compatibility and tracing

The [fixture catalogue](../tests/fixtures/media.py) identifies eight compressed
inputs for both consumers. The order is recorded in the build directory at
`tests/fixtures/compat.txt`. Extra files in the directory have no effect.

| Input | Displayed frames | Compatibility check |
| --- | ---: | --- |
| mpeg2-ipb.ts | 36 | VA submissions and DRM PRIME export |
| mpeg4-ipb.m4v | 16 | EGL against FFmpeg Xvid IDCT, peak delta 3 |
| vc1-ip.vc1 | 12 | EGL against software VC-1 |
| h264-ip.h264 | 12 | EGL against software H.264 |
| hevc-ip.hevc | 12 | EGL against software HEVC |
| vp8-ip.ivf | 12 | EGL against libvpx |
| vp9-inter.ivf | 24 | EGL against libvpx |
| av1-inter-8bit.ivf | 24 | EGL against dav1d |

These clips cover 148 displayed frames at 640×360 except VC-1 at 320×240.
The comparisons check visible planes in display order through EOF. Exact
comparisons are the default. MPEG-2 software IDCT rounding differs from
the vendor reference, so the **regression** suite checks normal, padded
and mixed allocations against VDPAU. The compatibility check works without
a VDPAU display. Review skipped profiles when reporting a new GPU.

```sh
meson compile -C "$b" trace-compat
NV_TRACE_MINOR=0 meson compile -C "$b" trace-compat
```

Each command builds the compressed inputs and tracer, runs FFmpeg using
NVIDIA's NVDEC client and prints a fresh archive path. Capture does not
require VA initialization, EGL presentation or raw reference generation.
Inspect `report.txt`, `capture.txt` and per-input logs. The summary includes
input hashes. A successful capture establishes recording and GPU identity.
Use the VA tests to verify decoding. [Review archives before sharing](rm-tracer.md).

## Routes and dependencies

`test_routes` applies to compatibility and regression. The number before
`@` is the NVIDIA minor or `auto`. The number after it is the DRM render
node suffix. Append `+linear` to expect linear presentation. For example,
after confirming device identities on the three-GPU machine, use

```sh
meson configure "$b" -Dtest_routes=0@129,1@130,0@130+linear,1@129+linear,0@128+linear,1@128+linear
meson test -C "$b" --suite regression-h264
```

With multiple routes, test names include the route. Use `--list` for the
exact names. The playback matrix uses its own `playback_routes` option.
The RM copy and timeout executables read `NVD_GPU` directly.

Install the [build and test dependencies](../README.md#run-the-va-api-hardware-checks).
The `fixture` and `regression` groups require GStreamer codec parser headers.
The `compat` group and host tests run without GStreamer. The optional
MPEG-1 reference utility also needs the parsers, VDPAU and X11 headers.
The VC-1 source can be supplied through `VC1_FATE_SAMPLE`. Set
`VA_SAMPLE_CACHE` to the absolute directory containing `vc1-samples`,
`h264-samples`, `hevc-samples` and `av1-samples` to share pinned downloads.
A failed required fixture build stops Meson before the selected tests run.
When changing FFmpeg or a reference device, use a fresh build directory
to regenerate cached outputs.

## Adding coverage

- Add an independent video to [media.py](../tests/fixtures/media.py).
  Specify its size, display count, format and encoder options. Mark it
  `compat=True` only if it belongs in every default trace. Validate important
  features explicitly, as the AV1 header checks do.
- [Fixture targets](../tests/fixtures/meson.build) generate one compressed
  output at a time and produce raw references only for pixel consumers.
  `compat-samples`, `vdpau-references` and `playback-samples` are optional
  preparation targets.
- Register case modes in [tests/meson.build](../tests/meson.build). The
  [hardware runner](../tests/hardware.py) shares driver selection and route
  verification with playback. Preserve exact frame counts and codec-specific
  checks such as pending VP9 writer retirement.
- Some codecs still use grouped shell checks with procedural generators in
  `samples/va`. Their test inputs and scratch files are prepared on demand.
  Add any new playback outputs to [streams.txt](../tests/playback/streams.txt).
  Meson builds those outputs by family because the recipes share intermediates.
  Browser filenames come from the options in the manual test page.
- Keep probes such as `egl-modifiers`, `msppp_probe` and the optional
  MPEG-1 VDPAU reference utility separate from automated pass/fail checks.
