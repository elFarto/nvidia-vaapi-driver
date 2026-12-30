#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT_DIR/build}"
RENDER_DEVICE="${RENDER_DEVICE:-/dev/dri/renderD128}"
INSTALL_DEPS=0
CLEAN_BUILD=0
RUN_TEST=1
BACKUP_PATH=""

usage() {
    cat <<'EOF'
Usage: ./install.sh [options]

Build and install this nvidia-vaapi-driver checkout.

Options:
  --deps            Install common build dependencies with the detected package manager.
  --clean           Remove the build directory before configuring.
  --build-dir DIR   Use a custom build directory. Default: ./build
  --render-device D Use a custom render node for the vainfo smoke test.
                    Default: /dev/dri/renderD128
  --no-test         Skip the vainfo smoke test after installation.
  -h, --help        Show this help.

Environment:
  BUILD_DIR         Same as --build-dir.
  RENDER_DEVICE    Same as --render-device.
EOF
}

run_sudo() {
    if [ "$(id -u)" -eq 0 ]; then
        "$@"
    else
        sudo "$@"
    fi
}

install_deps() {
    if command -v dnf >/dev/null 2>&1; then
        run_sudo dnf install -y \
            gcc meson ninja-build pkgconf-pkg-config \
            libva-devel libdrm-devel kernel-headers git python3 libva-utils
    elif command -v apt-get >/dev/null 2>&1; then
        run_sudo apt-get update
        run_sudo apt-get install -y \
            build-essential meson ninja-build pkg-config \
            libva-dev libdrm-dev git python3 vainfo
    elif command -v pacman >/dev/null 2>&1; then
        run_sudo pacman -S --needed \
            base-devel meson ninja pkgconf libva libdrm \
            git python libva-utils
    elif command -v zypper >/dev/null 2>&1; then
        run_sudo zypper install -y \
            gcc meson ninja pkg-config libva-devel libdrm-devel \
            git python3
    else
        echo "No supported package manager found. Install the build dependencies manually." >&2
        exit 1
    fi
}

driver_dir() {
    local dir=""
    if command -v pkg-config >/dev/null 2>&1; then
        dir="$(pkg-config --variable=driverdir libva 2>/dev/null || true)"
    fi

    if [ -n "$dir" ]; then
        printf '%s\n' "$dir"
    elif [ -d /usr/lib64/dri ]; then
        printf '%s\n' /usr/lib64/dri
    elif [ -d /usr/lib/x86_64-linux-gnu/dri ]; then
        printf '%s\n' /usr/lib/x86_64-linux-gnu/dri
    else
        printf '%s\n' /usr/lib64/dri
    fi
}

backup_existing_driver() {
    local dir target stamp
    dir="$(driver_dir)"
    target="$dir/nvidia_drv_video.so"
    if [ -e "$target" ]; then
        stamp="$(date +%Y%m%d-%H%M%S)"
        BACKUP_PATH="$target.backup-$stamp"
        run_sudo cp -a "$target" "$BACKUP_PATH"
        echo "Backed up existing driver to $BACKUP_PATH"
    fi
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --deps)
            INSTALL_DEPS=1
            ;;
        --clean)
            CLEAN_BUILD=1
            ;;
        --build-dir)
            shift
            if [ "$#" -eq 0 ]; then
                echo "--build-dir requires a value" >&2
                exit 2
            fi
            BUILD_DIR="$1"
            ;;
        --render-device)
            shift
            if [ "$#" -eq 0 ]; then
                echo "--render-device requires a value" >&2
                exit 2
            fi
            RENDER_DEVICE="$1"
            ;;
        --no-test)
            RUN_TEST=0
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

cd "$ROOT_DIR"

if [ "$INSTALL_DEPS" -eq 1 ]; then
    install_deps
fi

for cmd in git meson ninja python3 pkg-config; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "Missing command: $cmd. Run ./install.sh --deps or install dependencies manually." >&2
        exit 1
    fi
done

if ! pkg-config --atleast-version=1.23 libva; then
    echo "The ultra-direct branch requires libva 2.23 or newer (VA-API 1.23)." >&2
    exit 1
fi
./fetch-nvidia.sh

if [ "$CLEAN_BUILD" -eq 1 ]; then
    rm -rf "$BUILD_DIR"
fi

if [ -f "$BUILD_DIR/meson-private/coredata.dat" ]; then
    meson setup "$BUILD_DIR" --prefix=/usr --buildtype=release -Dc_std=c23 --reconfigure
else
    meson setup "$BUILD_DIR" --prefix=/usr --buildtype=release
fi

meson compile -C "$BUILD_DIR" va
backup_existing_driver
run_sudo meson install -C "$BUILD_DIR" --no-rebuild

if [ "$RUN_TEST" -eq 1 ]; then
    if command -v vainfo >/dev/null 2>&1 && [ -e "$RENDER_DEVICE" ]; then
        info=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$(driver_dir)" vainfo --display drm --device "$RENDER_DEVICE")
        printf '%s\n' "$info"
        if [[ $info != *"ultra-direct backend"* ]]; then
            echo "vainfo did not load the ultra-direct driver" >&2
            exit 1
        fi
    else
        echo "Skipping vainfo smoke test; install vainfo or set RENDER_DEVICE if needed."
    fi
fi

echo
echo "Installed nvidia-vaapi-driver from $ROOT_DIR"
if [ -n "$BACKUP_PATH" ]; then
    echo "Rollback command:"
    echo "  sudo install -m 0755 '$BACKUP_PATH' '$(driver_dir)/nvidia_drv_video.so'"
fi
