# VA-API application playback tests

Use a separate build directory to opt in. The regular build only runs the
hardware-independent runner checks. Meson builds the local driver as a test
dependency. Selected clips are built automatically.

```sh
b=build/playback
meson setup "$b" -Dplayback_apps=ffmpeg,gstreamer,firefox,chrome
meson test -C "$b" --suite playback --list
meson test -C "$b" --suite playback --logbase playback
```

Browsers open real windows in your desktop session using temporary profiles.
Cases run serially. The default clips are H.264, VP9 and AV1. Each test name
identifies the application, GPU pair, environment and file. For example,
`ffmpeg-auto@128-default-h264-ip.h264` uses automatic NVIDIA selection and
`/dev/dri/renderD128`.

## Generate the full inventory

The inventory comes from the fixture catalogue, `tests/playback/streams.txt`
and the browser page. Meson registers it even in an empty build. To prepare
everything in advance, optionally run `meson compile -C "$b" playback-samples`.

```sh
b=build/playback
meson setup --reconfigure "$b" -Dplayback_samples=all
meson test -C "$b" --suite playback --list
meson test -C "$b" --suite ffmpeg
```

The playback targets generate the following inputs.

- `$b/tests/fixtures` contains the standard clips and AV1 variants, including
  edge cases with verified headers. MPEG-1 has no VA profile and is excluded.
- `$b/tests/playback` contains the extra streams from the codec checks. The scripts
  in `samples/va` share the same recipes with `tests/check-va-*.sh`. Generation
  includes high-depth profiles, field variants and range mapping regardless
  of local decoder capabilities. The optional NVENC multi-slice case runs in HEVC regression.
- `meson compile -C "$b" codec-test` creates the interactive browser page. Serve the
  page with `python3 -m http.server -d "$b/codec-test" 8000`.

Use Bash, Python 3, curl, sha256sum and FFmpeg with libx264, libx265, libxvid,
libvpx, libaom, SVT-AV1 and dav1d. The first run downloads checksum-pinned
H.264 and VC-1/WMV3 streams. To reuse an existing cache, set
`VA_SAMPLE_CACHE` to the absolute path of the build directory containing
`h264-samples` and `vc1-samples`. The target needs no display or VA device.
Use `python3 tests/playback/playback.py --list "$b"` to list generated files.
The Meson `--list` command shows configured cases even before the files exist.

## Choose cases

Meson combines all four options and omits Chrome and Chromium cases with
`NVD_SPLIT_PLANES=1` because of the [GPU process crash](va-vulkan-import.md#chrome-x11-split-plane-crash).
This applies on both X11 and Wayland regardless of the variant name.
Confirm device numbering on the host first. The following example runs two NVIDIA decoders against both NVIDIA
nodes and an Intel node. The number before `@` is the NVIDIA minor passed to
`NVD_GPU`. The number after it is the DRM render node suffix.

```sh
meson configure "$b" \
  -Dplayback_routes=0@129,1@130,0@130,1@129,0@128,1@128 \
  -Dplayback_envs=default,split+NVD_SPLIT_PLANES=1 \
  -Dplayback_samples=h264-ip.h264,vp9-inter.ivf
meson test -C "$b" --suite ffmpeg
meson test -C "$b" --suite h264
meson test -C "$b" --suite '1@129'
meson test -C "$b" --suite split
meson test -C "$b" 'firefox-0@129-split-h264-ip.h264'
```

Each environment has a unique label followed by optional `+KEY=value` entries,
for example `split-debug+NVD_SPLIT_PLANES=1+GST_DEBUG=2`. Commas separate
variants. Avoid secrets since Meson records arguments and the environment.
The runner clears inherited `NVD_GPU` and `NVD_SPLIT_PLANES`, sets the requested
route, forces the local NVIDIA module and enables `NVD_LOG=debug`. It inherits
other variables. Split planes are a request and only affect eligible layouts.

## Interpret results

Every pass requires at least one successful `vaEndPicture` in the driver log.
All observed successful submissions must match the requested NVIDIA minor
(unless automatic) and the DRM device minor of the VA display. The latter
doesn't identify the desktop compositor's GPU. Browser device selection is
best effort. Wrong devices, software-only playback and missing submission
diagnostics fail the test.

- FFmpeg uses VA hardware frames and exports them to DRM PRIME through
  `hwmap`. Automatic output scaling is disabled so resolution changes do not
  insert a software scaler after DRM export. Empty output and FFmpeg errors
  fail the case.
- GStreamer needs `gst-inspect-1.0`, `gst-launch-1.0`, the `va` plugin,
  `fakevideosink` and the appropriate parsers. Each case uses a fresh registry
  and defaults to `GST_VA_ALL_DRIVERS=1`. It selects a VA decoder by device
  path, requires `video/x-raw(memory:DMABuf)` and checks that decoded buffers
  reach `fakevideosink`. Negotiation fails if only system or VA memory is available.
- Firefox and Chrome (or Chromium) use MP4 and WebM directly and remux raw
  streams with FFmpeg without re-encoding. MP4 remuxes shift timestamps to
  start at zero to avoid trimming initial AVC and HEVC frames. Browsers play a muted video from a
  temporary loopback page. Playback must reach
  the end with a positive frame count. The runner requests accelerated
  decoding. See the sandbox settings below before running local clips.

Chrome uses the [README launch settings](../README.md#chrome-and-chromium-setup)
for ANGLE Vulkan on X11 and ANGLE OpenGL when `WAYLAND_DISPLAY` is set.
The documented Wayland workaround disables Chrome's GPU sandbox, reducing
isolation. To opt in for local test clips, configure
`-Dplayback_envs=wayland+NV_TEST_DISABLE_GPU_SANDBOX=1`. This flag has no
effect on X11 or Firefox.

### Headless browser playback

When neither `DISPLAY` nor `WAYLAND_DISPLAY` is set, browser cases start a
private 1280×720 Weston headless display with GL and a virtual input seat
when supported. Missing Weston skips these cases. To exercise this path
even from a desktop, use `-Dplayback_envs=headless+NV_TEST_HEADLESS=1`
or force it for a single run of an existing build.

```sh
NV_TEST_HEADLESS=1 meson test -C "$b" --suite firefox --logbase firefox-headless
```

The render node after `@` selects the presentation GPU independently of
`NVD_GPU`. Weston's headless backend lacks the DRM backend's `--drm-device`
option. The runner selects the NVIDIA or Mesa EGL vendor for Weston alone
using the installed GLVND manifest. With multiple Mesa candidates it also
sets `DRI_PRIME` to the requested PCI address. Vendor selection alone cannot
pick between multiple proprietary NVIDIA GPUs.

Check the Weston log in the Meson test output. A mismatched render node
fails the case. When Weston omits the device (observed on NVIDIA 580),
the runner checks for a GL renderer and a single distinct render node
among Weston's open file descriptors. This is weaker evidence than a
renderer-reported node. Existing desktop compositors are left unchanged.

Firefox uses the route's render node via `MOZ_DRM_DEVICE`. Its own
`--headless` mode disables hardware video decoding. The test runner defaults
to `MOZ_DISABLE_RDD_SANDBOX=1` to load the build-tree module. This reduces
isolation, so use trusted clips. It applies to Firefox tests on both
existing desktops and private Weston or Xorg displays.

### Private Xorg on NVIDIA

Set `NV_TEST_XORG=1` to start a separate Xorg server for each browser
case targeting an NVIDIA render node. This takes precedence over an
existing desktop and the Weston fallback on NVIDIA. Other targets keep
their usual display selection. To use Weston for Intel in the same run,
set both options.

```sh
NV_TEST_XORG=1 NV_TEST_HEADLESS=1 meson test -C "$b" --suite firefox --logbase firefox-xorg
```

Use a test GPU with the NVIDIA Xorg driver, an Xorg binary that can run
as the test user, and `xauth`. The runner derives the PCI BusID from the
render node, disables physical displays and input discovery, and starts
a 1280×720 server with a private cookie, TCP disabled and no VT switch.
It waits for Xorg to allocate a display number and stops that server
when the case ends. No system Xorg configuration changes are needed.

The private display uses X11 EGL and the NVIDIA GLVND manifest when
available. Firefox also gets `widget.dmabuf.force-enabled`. On driver
470, leaving EGL vendor selection automatic could cause Firefox to fall
back to software after the first decoded picture. The runner rejects
reported graphics device resets and Firefox AVC/HEVC runs with fewer
successful VA submissions than the browser's frame count.

### Skips and logs

The full inventory includes known unsupported profiles and experimental streams.
The runner uses `ffprobe` and the selected VA display's advertised profile list
to skip clips whose VA profile is not available on that device. Advertised
experimental streams still run and may fail; see the
[coverage matrix](nvdec-codec-coverage.md#shared-decode-and-display-coverage)
for observed failures.

Missing applications, absent DRM nodes, missing desktop sessions without
weston for browsers, unadvertised VA profiles and unsupported adapters are
skips. Only FFmpeg covers
MPEG-4 Part 2, H.263, VC-1 and WMV3. Browsers also skip MPEG-2. Missing
requested files and missing VA decoder factories on an installed GStreamer
stack are failures.

Inspect `meson-logs/playback.txt` and `meson-logs/playback.json` under the build
directory when using `--logbase playback`. These smoke tests cannot rule out
partial software fallback, dropped frames or pixel corruption. Keep using
the Meson regression suites for exact output and cadence.

## FFmpeg 8.1.4 on RTX 5070

With driver 620.85.02 and `auto@128`, the 315-case playback inventory
passed 302 cases. All three AV1 resolution-change cases completed with
automatic scaling disabled. The remaining failures are visible in Meson.

- Three H.264 High 4:2:2 streams failed filter negotiation before any VA
  submission. The [direct H.264 client](h264-nvdec.md#ffmpeg-814-high-422-playback)
  exercises this format separately.
- Seven HEVC 4:2:2 and three high-depth HEVC 4:4:4 streams reported invalid
  VA surfaces. This includes paired fields and the RExt PCM stream. The
  [HEVC regression probe](hevc-nvdec.md#ffmpeg-814-surface-negotiation)
  translates format requests for pixel comparisons. The playback runner
  leaves the client's format negotiation unchanged.

## Firefox 162.0 on GTX 1060 with headless Weston

With NVIDIA 580.196.11 and Weston 15.0.2, the GTX 1060 decoded on both
`0@128` (Intel HD 4600 presentation) and `0@129` (GTX 1060 presentation).
Each route passed 26 H.264, seven HEVC and 11 VP9 cases with no failures.
Of 182 cases per route, 72 lacked a browser adapter and 66 required
unadvertised profiles. These included all VP8 and AV1 clips. This run
predated the [C2B0 surface format update](hevc-nvdec.md#gtx-1060-main-10-and-main-12).
With P010 and P012 enabled, a targeted Firefox rerun passed all four
previously skipped HEVC Main 10 and Main 12 clips on each route
(276 additional frames per route).

Firefox initially reported short frame counts for three interlaced H.264
and four HEVC streams on both routes. Rerunning all 22 raw AVC and HEVC
cases per route with `-avoid_negative_ts make_zero` restored the counts.
With that change, Firefox's reported totals matched the source counts
for each passing clip (1,860 frames per route). These counts include
dropped frames and do not verify displayed pixels. On the NVIDIA route
Weston logged `failed to initialize allocator` but started its NVIDIA GL
renderer and opened only `renderD129` among the render nodes.

## Firefox 162.0 with NVIDIA 470.256.02 and Weston 15.0.2

The headless matrix ran 182 cases per route. Skips cover missing browser
adapters and unadvertised VA profiles. The GTX 1060 ran 26 H.264, 11 HEVC
and 11 VP9 clips. The GTX 760 ran the 26 H.264 clips.

| Decode | Weston target | Passed | Weston startup failures | Skipped |
|---|---|---:|---:|---:|
| GTX 1060 | Intel HD 4600 | 48 | 0 | 134 |
| GTX 1060 | GTX 1060 | 0 | 48 | 134 |
| GTX 1060 | GTX 760 | 0 | 48 | 134 |
| GTX 760 | Intel HD 4600 | 26 | 0 | 156 |
| GTX 760 | GTX 1060 | 0 | 26 | 156 |
| GTX 760 | GTX 760 | 0 | 26 | 156 |

On Intel, every passing clip matched its source frame count (2,136 frames
from the GTX 1060 and 1,335 from the GTX 760). On NVIDIA, Weston reported
`EGL does not support surfaceless platform` before Firefox launched.
An experimental EGL device adapter started Weston on each NVIDIA GPU.
Firefox then attached an EGLStream buffer and Weston logged
`eglQueryWaylandBufferWL failed` before playback. The adapter is outside
the test runner.

All 148 cases blocked at Weston startup passed a separate FFmpeg VA
decode and DRM PRIME export run on the same routes. Export success alone
does not establish EGL import or display. See the
[HEVC plane import results](hevc-nvdec.md#gtx-1060-main-10-and-main-12).

### Direct Xorg results on 470.256.02

Two private Xorg servers ran concurrently with the Intel desktop. GLX
reported direct rendering on the requested GPU for both. All 148 eligible
cases reached the end in Firefox. Applying the stricter reset and fallback
checks to those logs gave the following results with block-linear
cross-card exports, before the R470 workaround.

| Decode | Xorg target | Passed | WebRender resets | Software fallback | Skipped |
|---|---|---:|---:|---:|---:|
| GTX 1060 | GTX 1060 | 44 | 0 | 4 | 134 |
| GTX 1060 | GTX 760 | 0 | 44 | 4 | 134 |
| GTX 760 | GTX 1060 | 0 | 26 | 0 | 156 |
| GTX 760 | GTX 760 | 26 | 0 | 0 | 156 |

The passing clips matched source frame totals (1,860 on the GTX 1060
and 1,335 on the GTX 760). Each Main 10 and Main 12 clip submitted three
pictures before Firefox logged a failure to create a VA video frame
surface. The other cross-card cases logged WebRender device resets
despite successful decode submissions. Single-browser retries using
the per-case Xorg launcher reproduced these results for H.264 on all
four routes and Main 10 on the GTX 1060. Pixel accuracy was not checked.

### Cross-card texture sampling on R470

Firefox resets coincided with NVIDIA Xid 13 (`TEX LAYOUT`) on the
rendering GPU. Outside Firefox, FFmpeg decoded `h264-ip.h264` on the
GTX 1060 and exported NV12 with modifier `0x03000000004fe011`.
Sampling the imported planes on the GTX 760 with `samplerExternalOES`
reproduced the fault and a luma mismatch on frame zero. Reading the
imported image as a framebuffer had missed this failure. The same
shader passed on the GTX 1060 with local tiled storage.

With linear RM system memory, Firefox passed 44 of 48 eligible cases
from the GTX 1060 to the GTX 760 and all 26 in reverse. All 3,195 frames
across the 70 passing cases were accounted for, with no WebRender resets
or kernel Xids. The four Main 10 and Main 12 cases still fell back after
three VA submissions. Firefox frame counts do not verify pixels.

The independent EGL shader check matched all 12 NV12 frames exactly on
both local routes, both cross-card routes and both exports to Intel.
Use `NV_TEST_SAMPLE=1` with the EGL checker to sample tiled NV12 through
the shader. `NV_TEST_LINEAR=1` already uses the shader and additionally
requires a linear modifier. Avoid forcing tiled cross-card exports on R470
because the fault can reset the rendering context.

### High-bit-depth HEVC on R470

With `MOZ_LOG=FFmpegVideo:5,Dmabuf:5`, Firefox 162 on the GTX 1060
logged P010 for Main 10 and P016 for Main 12. Both failed when Firefox
tried to create a separate R16 luma texture (`0x20363152`, pitch 1280)
during `VerifyTextureCreation`. NVIDIA EGL returned `EGL_BAD_MATCH`.
Enabling `media.ffmpeg.vaapi.force-surface-zero-copy` produced the same
failure. The [composed P010 probe](hevc-nvdec.md#gtx-1060-main-10-and-main-12)
used an external texture, which would require a different Firefox import path.

On the same driver, use the GTX 1060 decoder with Intel HD 4600
presentation (`0@128` on this host). Firefox completed all four clips
with 120, 120, 24 and 12 VA submissions respectively for
`hevc-10-main10.mp4`, `hevc-12-main12.mp4`, `hevc-va-main10.hevc`
and `hevc-va-main12.hevc`. Keep the NVIDIA presentation cases in the
suite to detect changes in EGL or Firefox support.

## GStreamer 1.28.10 on RTX 5070

The default `auto@128` run with NVIDIA 620.85.02 used the in-tree driver
and the GStreamer `va` plugin. Reproduce it after generating the full
inventory with `meson test -C "$b" --suite gstreamer --logbase gst-dmabuf`.

Of 182 clips, 99 passed, 14 failed and 69 were skipped because the plugin
had no VA decoder for MPEG-4 Part 2, H.263, VC-1 or WMV3. All AV1 (30),
VP8 (11), VP9 (17) and MPEG-2 (3) clips passed, along with 26 of 32 H.264
and 12 of 20 HEVC clips. A separate check confirmed EOS and matched sink
buffer counts against `ffprobe -count_frames` for each passing clip
(3,265 frames total).

Two groups failed before the first `vaEndPicture` call.

- `vah264dec` omitted High 10 and High 4:2:2 from its sink caps. Three
  clips of each profile failed to link or negotiate.
- `vah265dec` advertised the corresponding HEVC profiles but exposed only
  NV12, P010_10LE, P012_LE and Y444 output formats. All five 4:2:2 and
  three high-depth 4:4:4 clips failed output negotiation. The 8-bit 4:4:4
  clip passed.

Every case retained its previous result when switching from `fakesink`
to `fakevideosink` with mandatory DMA-BUF output. Sink caps for the 99
passing clips showed NV12 (78), P010 (15) and P012 (5) with NVIDIA modifier
`0x0300000000606011`, plus YU24 (1) without an explicit modifier.
The original `fakesink` required `vaGetImage` for all 120 frames of
`h264-high.mp4` even after enabling writable export.

With [writable exports](va-api-design.md#writable-dma-buf-exports) enabled,
the forced path delivered all 120 frames as DMA-BUF memory with NV12
modifier `0x0300000000606011`. A libva trace showed 12 successful
read/write exports with separate layers (flags `0x7`) and no
`vaGetImage` calls. This checks buffer delivery without exercising client
writes or verifying pixels.
