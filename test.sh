#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
export LIBVA_DRIVER_NAME=nvidia
export LIBVA_DRIVERS_PATH="${BUILD_DIR:-$root/build}"
export NVD_LOG="${NVD_LOG:-debug}"
if [ ! -f "$LIBVA_DRIVERS_PATH/nvidia_drv_video.so" ]; then
    echo "Missing local driver in $LIBVA_DRIVERS_PATH. Build it with Meson first." >&2
    exit 1
fi
exec mpv -v --hwdec=vaapi --hwdec-codecs=all "$@"
