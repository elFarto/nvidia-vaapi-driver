#!/bin/sh
set -eu

cd "$(dirname "$0")"

checkout() {
    repo=$1
    header=$2
    if [ -e "$repo" ] || [ -L "$repo" ]; then
        if [ ! -f "$repo/$header" ]; then
            echo "Cannot use $repo: missing $header. Leaving it untouched." >&2
            exit 1
        fi
        echo "Using existing $repo"
    else
        git clone --depth 1 "https://github.com/NVIDIA/$repo.git" "$repo"
    fi
}

checkout open-gpu-doc classes/video/nvdec_drv.h
checkout open-gpu-kernel-modules src/common/sdk/nvidia/inc/nvos.h
