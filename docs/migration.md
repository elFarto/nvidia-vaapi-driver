# Moving to ultra-direct

This branch replaces the CUDA and CUVID decoder and both export backends
with direct Linux driver submission. The initial import comes from
`nvdec-compat` revision `110f7f5` with updated MPEG-2 and MPEG-4 test notes.
The module name, libva entry point and installation path stay the same.
Use a separate build directory for each branch and try the
[local build](../README.md#build-and-installation) before installing.

## Build changes

Use a C23 compiler, Meson 1.3+, Python 3, libdrm and libva 2.23+ development
files. Building the driver no longer requires ff-nvcodec-headers, EGL or
GStreamer. The tracer, tests and sample generators have their own dependencies.

`./fetch-nvidia.sh` clones the current default branches of NVIDIA's
open-gpu-doc and open-gpu-kernel-modules. It leaves existing checkouts alone.
CI uses fresh checkouts to catch header changes. For offline packaging, supply
both trees with `-Dopen_gpu_doc=/path/to/open-gpu-doc` and
`-Dopen_gpu_kernel_modules=/path/to/open-gpu-kernel-modules`.

## Existing settings

| Setting | Action |
| --- | --- |
| `LIBVA_DRIVER_NAME=nvidia` | Keep. |
| `NVD_LOG=1` | Debug messages go to stderr. Use a path containing a slash to append to a file. |
| `NVD_WAIT_ON_END_PICTURE=1` | Keep for clients that read exported surfaces without synchronising. Other clients can leave it unset. |
| `NVD_BACKEND` | Remove. This branch has one implementation. |
| `NVD_SINGLE_BUFFER` | Remove. Single-object export is the default. |
| `NVD_MAX_INSTANCES`, `NVD_MAX_DETACHED_BACKING_IMAGES`, `NVD_MAX_DETACHED_BACKING_IMAGE_BYTES` | Remove. These controls have no effect. |

The driver imports DRM PRIME 2 and 3 descriptors. Clients using the older
DRM PRIME external buffer structure need to switch to a descriptor that
includes the layout modifier.

## Verification and limitations

Run the original client regressions with the local module on an NVIDIA GPU.

```sh
meson setup --reconfigure build -Dtest_groups=legacy
RENDER_NODE=/dev/dri/renderD128 meson test -C build --suite legacy --print-errorlogs
```

The reimport test uses DRM PRIME 2 for each teardown order and checks
that only live surfaces retain descriptors. The render-node test enumerates
NVIDIA nodes. See [the full matrix](testing-infrastructure.md) and
[application playback tests](va-playback.md) for additional checks.

Review [codec coverage](nvdec-codec-coverage.md) before deploying. Known
issues on driver 470.256.02 include [GTX 760 MPEG-4 corruption](mpeg4-nvdec.md#gtx-760-block-displacement-and-ghosting),
[MPEG-2 wraparound](mpeg2-nvdec.md#r470-wraparound-follow-up),
[high-depth HEVC EGL import](va-playback.md#high-bit-depth-hevc-on-r470)
and DMA-BUF reimport failures on the tested GTX 760 and GTX 1060.
