"""Compare hardware-decoded GOPs across damaged MPEG-2 streams and partial EOF."""
import argparse
import os
from pathlib import Path
import re
import subprocess


def generate(out):
    clean = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=size=320x240:rate=30',
        '-frames:v', '24', '-c:v', 'mpeg2video', '-threads', '1', '-g', '8', '-bf', '0',
        '-flags', '+cgop', '-sc_threshold', '1000000000', '-q:v', '4', '-f', 'mpeg2video', '-'])
    start = b'\0\0\1\xb3'
    groups = [start + group for group in clean.split(start)[1:]]
    if len(groups) != 3:
        raise ValueError('expected three closed GOPs')
    gop = groups[1]
    slices = list(re.finditer(rb'\x00\x00\x01[\x01-\x0f]', gop))
    # Middle slice of the first picture in the middle GOP.
    a, b = slices[7].start(), slices[8].start()
    cut = a + (b - a) // 2
    variants = {
        'control': clean,
        'missing-slice': groups[0] + gop[:a] + gop[b:] + groups[2],
        'empty-slice': groups[0] + gop[:a+4] + gop[b:] + groups[2],
        'partial-slice': groups[0] + gop[:cut] + gop[b:] + groups[2],
        'truncated-gop': groups[0] + gop[:cut] + groups[2],
        'partial-eof': groups[0] + gop[:cut],
        'suffix': groups[2],
        'prefix': groups[0],
    }
    for name, data in variants.items():
        (out / (name + '.m2v')).write_bytes(data)


def decode(name, out, env, node):
    result = subprocess.run([
        'ffmpeg', '-nostdin', '-v', 'warning', '-filter_threads', '1',
        '-hwaccel', 'vaapi', '-hwaccel_device', node, '-hwaccel_output_format', 'vaapi',
        '-i', str(out / (name + '.m2v')), '-vf', 'format=vaapi,hwdownload,format=nv12',
        '-fps_mode', 'passthrough', '-f', 'framemd5', '-'],
        capture_output=True, text=True, env=env, timeout=30)
    (out / (name + '.log')).write_text(result.stderr)
    submissions = re.findall(r'vaEndPicture context (0x\w+) -> 0 \(decode (\d+), DRM (\d+)\)', result.stderr)
    expected = (env.get('NVD_GPU'), Path(node).name.removeprefix('renderD'))
    if result.returncode or len(set(submissions)) != 1 or submissions[0][2] != expected[1] or (
            expected[0] and submissions[0][1] != expected[0]):
        raise RuntimeError(f'{name}: unexpected status or VA route; see {out}/{name}.log')
    return [line.rsplit(',', 1)[1].strip() for line in result.stdout.splitlines() if line and not line.startswith('#')]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('build', 'node', 'gpu', 'out'):
        parser.add_argument(arg)
    args = parser.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    generate(out)
    env = dict(os.environ, LIBVA_DRIVERS_PATH=str(Path(args.build).resolve()),
               LIBVA_DRIVER_NAME='nvidia', NVD_LOG='debug')
    if args.gpu != 'auto':
        env['NVD_GPU'] = args.gpu
    else:
        env.pop('NVD_GPU', None)
    control, prefix, suffix = [decode(n, out, env, args.node) for n in ('control', 'prefix', 'suffix')]
    assert len(control) == 24 and len(prefix) > 1 and len(suffix) > 1
    assert control[:len(prefix)] == prefix and control[-len(suffix):] == suffix
    for name in ('missing-slice', 'empty-slice', 'partial-slice', 'truncated-gop', 'partial-eof'):
        frames = decode(name, out, env, args.node)
        assert frames[:len(prefix)] == prefix, name
        if name != 'partial-eof':
            assert frames[-len(suffix):] == suffix, name
        print(f'{name}: {len(frames)} frames, {len(prefix)} prefix matched, '
              f'{0 if name == "partial-eof" else len(suffix)} recovery frames matched', flush=True)


if __name__ == '__main__':
    main()
