#!/usr/bin/env bash
# Check MPEG-4 prediction/rounding fixtures and damaged-stream behavior.
set -euo pipefail
cd "$(dirname "$0")/.."
build=$(realpath "${1:-build}")
node=${2:-/dev/dri/renderD128}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
python3 samples/va/mpeg4.py "$tmp"

compare() {
    local input=$1 size=$2 frames=$3 limit=${4:-3} decoder=${5:-software}
    local -a dec=(-threads 1 -hwaccel none -idct xvid)
    if [[ $decoder == cuvid ]]; then
        echo "Checking $input against CUVID (exact)"
        dec=(-hwaccel cuda)
        limit=0
    fi
    echo "$input"
    ffmpeg -nostdin -v error -xerror "${dec[@]}" -i "$input" -map 0:v:0 \
        -pix_fmt nv12 -fps_mode passthrough -f rawvideo -y "$tmp/ref.nv12"
    local bytes actual
    bytes=$(stat -c %s "$tmp/ref.nv12")
    actual=$((bytes * 2 / (3 * ${size%x*} * ${size#*x})))
    [[ $actual -ge $frames ]]
    local output
    output=$(LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$build" \
        NV_TEST_DRM="$node" NV_TEST_REFERENCE="$tmp/ref.nv12" NV_TEST_VIDEO="${size}x$actual" \
        NV_TEST_MAX_DELTA="$limit" LD_PRELOAD="$build/libva-mpeg2-egl.so" \
        ffmpeg -nostdin -v error -xerror -filter_threads 1 \
        -init_hw_device "drm=out:$node" -filter_hw_device out \
        -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
        -i "$input" -map 0:v:0 -vf hwmap=mode=read,format=drm_prime -fps_mode passthrough \
        -f null - 2>&1) || { echo "$output" >&2; exit 1; }
    echo "$output"
    grep -qx "Matched $actual NV12 frames" <<<"$output"
}

for name in acpred fourmv qpel combined partitioned-tools round0 round1; do
    compare "$tmp/$name.m4v" 640x360 16 3
done
for name in h263-q9 h263-q12 h263-q20 h263-q31 h263-q20-gob; do
    compare "$tmp/$name.h263" 352x288 12 5
done
compare "$tmp/h263-escape.h263" 128x96 1 3

if ffmpeg -nostdin -v error -xerror -hwaccel cuda -i "$tmp/field-tools-tff.m4v" \
    -frames:v 1 -pix_fmt nv12 -f rawvideo -y "$tmp/cuda-probe.nv12" 2>/dev/null; then
    for name in field-tools-tff field-tools-bff; do
        compare "$tmp/$name.m4v" 640x360 16 0 cuvid
    done
else
    echo "Skipping interlaced field prediction against CUVID (CUDA decode unavailable)" >&2
fi

python3 - "$tmp" "$build" "$node" <<'PY'
from pathlib import Path
import os
import subprocess
import sys

tmp, build, node = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
width, height = 352, 288
frame_bytes = width * height * 3 // 2
va_env = os.environ | {
    'LIBVA_DRIVER_NAME': 'nvidia',
    'LIBVA_DRIVERS_PATH': build,
    'NVD_LOG': 'error',
}


def run(args, env=None):
    return subprocess.run(args, env=env, capture_output=True, text=True, timeout=30)


def va_decode(path, out, fmt):
    return run([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', fmt, '-filter_threads', '1',
        '-init_hw_device', f'drm=out:{node}', '-filter_hw_device', 'out',
        '-hwaccel', 'vaapi', '-hwaccel_device', node, '-hwaccel_output_format', 'vaapi',
        '-i', str(path), '-map', '0:v:0', '-vf', 'hwdownload,format=nv12',
        '-pix_fmt', 'nv12', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-y', str(out),
    ], env=va_env)


def sw_decode(path, out, fmt):
    return run([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', fmt, '-threads', '1',
        '-hwaccel', 'none', '-idct', 'xvid', '-i', str(path), '-map', '0:v:0',
        '-pix_fmt', 'nv12', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-y', str(out),
    ])


def frames(path):
    return path.stat().st_size // frame_bytes if path.exists() else 0


for name in ('corrupt-b.m4v', 'truncate-last.m4v'):
    src = tmp / 'damaged' / name
    va = tmp / f'{name}.va.nv12'
    sw = tmp / f'{name}.sw.nv12'
    result = va_decode(src, va, 'm4v')
    assert result.returncode == 0, (name, result.stderr)
    assert frames(va) == 12, (name, frames(va))
    result = sw_decode(src, sw, 'm4v')
    assert result.returncode == 0, (name, result.stderr)
    assert frames(sw) == 12, (name, frames(sw))
    actual, expected = va.read_bytes(), sw.read_bytes()
    differing = []
    for i in range(12):
        block = slice(i * frame_bytes, (i + 1) * frame_bytes)
        peak = max(abs(a - b) for a, b in zip(actual[block], expected[block]))
        if peak > 3:
            differing.append((i, peak))
    assert len(differing) == 1 and differing[0][1] > 20, (name, differing)
    print(f'{name}: 12 frames, concealed frame {differing[0][0]} '
          f'(peak delta {differing[0][1]}), remaining frames within 3')

for name, fmt in (
    ('partitioned-truncate.m4v', 'm4v'),
    ('rvlc-truncate.m4v', 'm4v'),
    ('truncate-last.h263', 'h263'),
    ('corrupt.h263', 'h263'),
):
    src = tmp / 'damaged' / name
    va = tmp / f'{name}.va.nv12'
    result = va_decode(src, va, fmt)
    assert result.returncode == 0, (name, result.stderr)
    count = frames(va)
    assert 10 <= count < 12, (name, count)
    assert 'Failed to end picture decode issue' in result.stderr, (name, result.stderr)
    print(f'{name}: clean packet rejection, {count} valid frames before/after damage')
PY

echo "Matched all MPEG-4/H.263 tool and damaged-stream checks"
