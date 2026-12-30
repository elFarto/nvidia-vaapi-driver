"""List recipes at Meson setup, then produce one requested build output."""
from dataclasses import dataclass
import hashlib
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FFMPEG = [os.getenv('FFMPEG', 'ffmpeg'), '-nostdin', '-y', '-v', 'error', '-xerror']
PIXELS = {'nv12': 'nv12', 'p010': 'p010le', 'p012': 'p012le'}


@dataclass(frozen=True)
class Clip:
    frames: int
    options: str
    size: str = '640x360'
    fmt: str = 'nv12'
    compat: bool = False


clips = {
    'mpeg2-ipb.ts': Clip(36, '-c:v mpeg2video -g 12 -bf 2 -q:v 4 -f mpegts', compat=True),
    'mpeg4-ipb.m4v': Clip(16, '-c:v mpeg4 -profile:v 15 -g 12 -bf 2 -q:v 3 -ps 0', compat=True),
    'vc1-ip.vc1': Clip(12, '-c:v copy -f vc1', '320x240', compat=True),
    'h264-ip.h264': Clip(12, '-c:v libx264 -profile:v baseline -x264-params '
                         'ref=1:bframes=0:keyint=12:min-keyint=12:scenecut=0:aud=1:slices=1', compat=True),
    'hevc-ip.hevc': Clip(12, '-c:v libx265 -profile:v main -x265-params pools=none:frame-threads=1:'
                         'log-level=error:ref=1:bframes=0:keyint=12:min-keyint=12:scenecut=0:aud=1:weightp=0:wpp=0:slices=1',
                         compat=True),
    'vp8-ip.ivf': Clip(12, '-c:v libvpx -crf 20 -b:v 1M -g 12 -auto-alt-ref 0 -lag-in-frames 0', compat=True),
    'vp9-inter.ivf': Clip(24, '-g 12', compat=True),
    'av1-inter-8bit.ivf': Clip(24, '-c:v libaom-av1 -cpu-used 8 -g 12', compat=True),
    'mpeg2-ip.ts': Clip(36, '-c:v mpeg2video -g 12 -bf 0 -q:v 4 -f mpegts'),
    'mpeg4-ip.m4v': Clip(12, '-c:v mpeg4 -profile:v 0 -g 12 -bf 0 -q:v 4 -ps 0'),
    'vp9-key.ivf': Clip(1, ''),
    'vp9-display-order.ivf': Clip(24, '-g 48 -auto-alt-ref 4 -lag-in-frames 25'),
    'vp9-segmentation.ivf': Clip(24, '-g 12 -aq-mode 1'),
    'vp9-tiles.ivf': Clip(24, '-g 12 -threads 1 -tile-columns 1 -tile-rows 1'),
    'vp9-inter-10bit.ivf': Clip(24, '-g 12', fmt='p010'),
    'vp9-inter-12bit.ivf': Clip(24, '-g 12', fmt='p012'),
    'vp9-small.ivf': Clip(12, '-g 12', '284x160'),
    'vp9-padded.ivf': Clip(20, '-g 10', '398x258'),
    'vp9-hd.ivf': Clip(12, '-g 12', '1920x1080'),
    'vp9-keys.ivf': Clip(24, '-g 12 -force_key_frames expr:eq(n,0)+eq(n,5)+eq(n,12)'),
    'vp9-error-resistant.ivf': Clip(24, '-g 12 -error-resilient 1'),
    'vp9-small-10bit.ivf': Clip(12, '-g 12', '284x160', 'p010'),
    'vp9-small-10bit-long.ivf': Clip(24, '-g 12', '284x160', 'p010'),
    'vp9-small-12bit.ivf': Clip(12, '-g 12', '284x160', 'p012'),
    # libvpx needs a single thread to retain the requested tile rows.
    'vp9-tiles-4x1.ivf': Clip(6, '-g 6 -threads 1 -tile-columns 2', '1088x384'),
    'vp9-tiles-4x4-10bit.ivf': Clip(6, '-g 6 -threads 1 -tile-columns 2 -tile-rows 2', '1024x512', 'p010'),
    'vp9-tiles-1x4-12bit.ivf': Clip(6, '-g 6 -threads 1 -tile-rows 2', '398x512', 'p012'),
    'vp9-intra-only-reference-640x360.ivf': Clip(2, 'pair'),
    'vp9-intra-only-reference-384x216.ivf': Clip(2, 'pair'),
    'vp9-larger-last.ivf': Clip(2, 'pair', '384x216'),
    'vp9-history-0.ivf': Clip(2, 'history', '128x72'),
    'vp9-history-1.ivf': Clip(2, 'history', '128x72'),
    'av1-key.ivf': Clip(1, '-c:v libaom-av1 -cpu-used 4 -crf 28 -vf crop=160:120,tile=4x3 -usage allintra '
                       '-aom-params tune-content=screen:enable-intrabc=1:enable-cdef=0:enable-restoration=0'),
    'av1-key-10bit.ivf': Clip(1, '-c:v libaom-av1 -cpu-used 8 -crf 28', fmt='p010'),
    'av1-key-10bit-q3.ivf': Clip(1, '-c:v libaom-av1 -cpu-used 8 -crf 55', fmt='p010'),
    'av1-inter-10bit.ivf': Clip(24, '-c:v libaom-av1 -cpu-used 8 -g 12', fmt='p010'),
    'av1-segmentation.ivf': Clip(24, '-c:v libaom-av1 -threads 4 -g 24 -cpu-used 6 -aq-mode 1'),
    'av1-segmentation-temporal.ivf': Clip(20, '-c:v libaom-av1 -threads 4 -g 20 -cpu-used 4 -aq-mode 1 '
                                         '-crf 35 -lag-in-frames 8 -aom-params enable-restoration=0'),
    'av1-restoration.ivf': Clip(24, '-c:v libaom-av1 -threads 4 -g 24 -cpu-used 4 -aq-mode 1 '
                               '-crf 35 -aom-params enable-restoration=1'),
    'av1-superres.ivf': Clip(24, '-c:v libsvtav1 -threads 4 -g 12 -preset 8 -crf 40 -svtav1-params '
                            'superres-mode=1:superres-denom=13:superres-kf-denom=13:enable-restoration=1'),
    'av1-grain.ivf': Clip(24, '-c:v libaom-av1 -threads 4 -g 12 -cpu-used 8 -aom-params film-grain-test=1'),
    'av1-grain-10bit.ivf': Clip(24, '-c:v libaom-av1 -threads 4 -g 12 -cpu-used 8 -aom-params film-grain-test=2',
                               fmt='p010'),
    'av1-128sb-8bit.ivf': Clip(12, '-c:v libaom-av1 -threads 4 -g 12 -cpu-used 4 -crf 32 -aom-params sb-size=128:enable-restoration=1:enable-cdef=1',
        '640x360', 'nv12'),
    'av1-128sb-10bit.ivf': Clip(8, '-c:v libaom-av1 -threads 4 -g 8 -cpu-used 4 -crf 32 -aom-params sb-size=128:enable-restoration=1:enable-cdef=1',
        '320x180', 'p010'),
    'av1-tiles-nonuniform-8bit.ivf': Clip(8, '-c:v libaom-av1 -threads 4 -g 8 -cpu-used 4 -crf 32 -aom-params tile-width=3,7:tile-height=2,5:num-tile-groups=2',
        '640x448', 'nv12'),
    'av1-restoration-10bit.ivf': Clip(16, '-c:v libaom-av1 -threads 4 -g 16 -cpu-used 4 -aq-mode 1 -crf 35 -aom-params enable-restoration=1',
        '640x360', 'p010'),
    'av1-qm-deltaq-8bit.ivf': Clip(12, '-c:v libaom-av1 -threads 4 -g 12 -cpu-used 4 -crf 35 -aom-params enable-qm=1:qm-min=0:qm-max=15:deltaq-mode=1:enable-chroma-deltaq=1:delta-lf-mode=1',
        '640x360', 'nv12'),
    'av1-lossless-8bit.ivf': Clip(4, '-c:v libaom-av1 -threads 4 -g 4 -cpu-used 4 -aom-params lossless=1',
        '320x180', 'nv12'),
    'av1-cdf-disabled-8bit.ivf': Clip(12, '-c:v libaom-av1 -threads 4 -g 12 -cpu-used 4 -crf 32 -aom-params cdf-update-mode=0',
        '320x180', 'nv12'),
    'av1-sframes-8bit.ivf': Clip(24, '-c:v libsvtav1 -preset 8 -crf 32 -g 24 -svtav1-params sframe-dist=4:sframe-mode=2:forced-max-frame-width=640:forced-max-frame-height=360',
        '640x360', 'nv12'),
    'av1-reduced-refs-8bit.ivf': Clip(32, '-c:v libaom-av1 -threads 2 -g 32 -cpu-used 6 -crf 32 -aom-params enable-order-hint=0:max-reference-frames=3',
        '384x216', 'nv12'),
    'av1-four-columns-10bit.ivf': Clip(8, '-c:v libaom-av1 -threads 4 -g 8 -cpu-used 6 -crf 32 -aom-params tile-columns=2:tile-rows=0:num-tile-groups=4',
        '1024x320', 'p010'),
}

# Assert the encoder actually emitted the feature the test exercises.
HEADERS = {
    'av1-128sb-8bit': [
        r'use_128x128_superblock\s+1 = 1',
    ],
    'av1-128sb-10bit': [
        r'use_128x128_superblock\s+1 = 1',
    ],
    'av1-tiles-nonuniform-8bit': [
        r'uniform_tile_spacing_flag\s+0 = 0',
        r'width_in_sbs_minus_1\[0\]\s+010 = 2',
        r'width_in_sbs_minus_1\[1\]\s+111 = 6',
        r'height_in_sbs_minus_1\[0\]\s+010 = 1',
        r'height_in_sbs_minus_1\[1\]\s+111 = 4',
        r'tg_start\s+10 = 2',
    ],
    'av1-restoration-10bit': [
        r'lr_type\[[0-2]\]\s+(01|10|11) = [1-3]',
    ],
    'av1-qm-deltaq-8bit': [
        r'using_qmatrix\s+1 = 1',
        r'delta_q_present\s+1 = 1',
        r'delta_lf_present\s+1 = 1',
    ],
    'av1-lossless-8bit': [
        r'base_q_idx\s+00000000 = 0',
    ],
    'av1-cdf-disabled-8bit': [
        r'disable_cdf_update\s+1 = 1',
    ],
    'av1-sframes-8bit': [
        r'max_frame_width_minus_1\s+[01]+ = 639',
        r'max_frame_height_minus_1\s+[01]+ = 359',
        r'frame_type\s+11 = 3',
    ],
    'av1-reduced-refs-8bit': [
        r'enable_order_hint\s+0 = 0',
        r'frame_type\s+01 = 1',
    ],
    'av1-four-columns-10bit': [
        r'tg_start\s+11 = 3',
        r'tg_end\s+00 = 0',
    ],
}


def vc1_source(tmp):
    cache = Path(os.environ.get('VA_SAMPLE_CACHE', '.')) / 'vc1-samples/SA00050.vc1'
    source = Path(os.environ.get('VC1_FATE_SAMPLE', cache))
    if not source.exists() and 'VC1_FATE_SAMPLE' not in os.environ:
        if os.getenv('NV_TEST_OFFLINE') == '1':
            raise FileNotFoundError(f'Set VC1_FATE_SAMPLE or populate {cache}')
        source = tmp / 'SA00050.vc1'
        subprocess.run(['curl', '-fsSL', '--max-time', '60', 'https://fate-suite.ffmpeg.org/vc1/SA00050.vc1',
                        '-o', source], check=True)
    if hashlib.sha256(source.read_bytes()).hexdigest() != '29cf8bebc87be73a1b7a6169aff4c1c36d8891a20c200da7676560fefe3e461c':
        raise ValueError(f'Invalid VC-1 source: {source}')
    return source


def testsrc(size, frames):
    return FFMPEG + ['-f', 'lavfi', '-i', f'testsrc2=size={size}:rate=30', '-frames:v', str(frames), '-an']


def vp9_sequence(path, clip):
    tool = [sys.executable, ROOT / 'samples/va/vp9-reference.py']
    opts = ['-c:v', 'libvpx-vp9', '-colorspace', 'bt470bg', '-threads', '1', '-auto-alt-ref', '0']
    if clip.options == 'history':
        seed = path.parent / 'seed.ivf'
        subprocess.run(testsrc(clip.size, 6) + opts + ['-frame-parallel', '0', '-lag-in-frames', '0', '-g', '60', seed],
                       check=True)
        subprocess.run(tool + ['--history', seed, path.stem[-1], path], check=True)
    else:
        visible, hidden = path.parent / 'visible.ivf', path.parent / 'hidden.ivf'
        opts += ['-error-resilient', '1', '-tile-columns', '0']
        size = '640x360' if '640x360' in path.name else '384x216'
        subprocess.run(testsrc('640x360', 2) + opts + [visible], check=True)
        subprocess.run(testsrc(size, 2) + opts + ['-vf', 'hflip', hidden], check=True)
        if path.stem == 'vp9-larger-last':
            visible, hidden = hidden, visible
        subprocess.run(tool + [visible, hidden, path], check=True)


def generate(path):
    clip = clips[path.name]
    if clip.options in ('pair', 'history'):
        return vp9_sequence(path, clip)
    if path.suffix == '.vc1':
        cmd = FFMPEG + ['-f', 'vc1', '-i', vc1_source(path.parent), '-frames:v', str(clip.frames)]
    else:
        pixels = {'nv12': 'yuv420p', 'p010': 'yuv420p10le', 'p012': 'yuv420p12le'}
        cmd = testsrc(clip.size, clip.frames) + ['-pix_fmt', pixels[clip.fmt]]
    if path.name.startswith('vp9-'):
        cmd += ['-c:v', 'libvpx-vp9', '-crf', '32', '-b:v', '0', '-tile-columns', '0']
        if clip.fmt != 'nv12':
            cmd += ['-profile:v', '2']
        if clip.frames > 1:
            cmd += ['-frame-parallel', '0', '-auto-alt-ref', '0']
    cmd += clip.options.split()
    if path.stem == 'vp9-display-order':
        cmd += ['-passlogfile', path.parent / 'vp9']
        subprocess.run(cmd + ['-pass', '1', '-f', 'null', '-'], check=True)
        cmd += ['-pass', '2']
    subprocess.run(cmd + [path], check=True)
    if path.stem in HEADERS:
        trace = subprocess.run(['ffmpeg', '-nostdin', '-v', 'trace', '-i', path, '-map', '0:v:0', '-c', 'copy',
                                '-bsf:v', 'trace_headers', '-f', 'null', '-'], stderr=subprocess.PIPE,
                               text=True, check=True)
        for pattern in HEADERS[path.stem]:
            if not re.search(pattern, trace.stderr):
                raise ValueError(f'{path.name}: missing AV1 header feature {pattern}')


def reference(src, path, vendor):
    clip = clips[src.name]
    opts = {'vp9': ['-c:v', 'libvpx-vp9'], 'vp8': ['-c:v', 'libvpx'],
            'mpeg4': ['-threads', '1', '-idct', 'xvid'], 'av1': ['-c:v', 'libdav1d', '-filmgrain', '1']}
    decoder = opts.get(src.name.split('-')[0], [])
    conversion = ['-pix_fmt', PIXELS[clip.fmt]]
    if vendor:
        decoder = ['-hwaccel', 'vdpau', '-hwaccel_output_format', 'vdpau']
        conversion = ['-vf', 'hwdownload,format=nv12']
    subprocess.run(FFMPEG + decoder + ['-i', src, '-map', '0:v:0', '-noautoscale'] + conversion +
                   ['-fps_mode', 'passthrough', '-f', 'rawvideo', path], check=True)
    w, h = map(int, clip.size.split('x'))
    if path.stat().st_size != w * h * clip.frames * 3 // (2 if clip.fmt == 'nv12' else 1):
        raise ValueError(f'Unexpected reference length for {src}')


if __name__ == '__main__':
    if sys.argv[1] == 'compat':
        for name, clip in clips.items():
            if clip.compat:
                print(name)
    elif sys.argv[1] == 'list':
        for name, clip in clips.items():
            print(name, 'compat' if clip.compat else 'extra', clip.fmt)
    else:
        output = Path(sys.argv[-1])
        with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
            staged = Path(tmp) / output.name
            if sys.argv[1] in ('reference', 'vdpau'):
                reference(Path(sys.argv[2]), staged, sys.argv[1] == 'vdpau')
            else:
                generate(staged)
            staged.replace(output)
