"""Execute one Meson media case using the local driver."""
import filecmp
import hashlib
import re
from pathlib import Path
import subprocess
import sys
import tempfile

from fixtures.media import clips, PIXELS
from playback.playback import driver_profiles, environment, PROFILES, sample_profile, skip, verify


def check_profile(env, device, src):
    profiles = driver_profiles(env, device)
    if not profiles:
        raise RuntimeError(f'Could not query VA profiles on {device}')
    profile = sample_profile(src)
    if profile is not None and profile not in profiles:
        skip(f'Driver does not advertise {PROFILES[profile]}')


def run(route, module, mode, src, ref=None):
    driver = Path(module).resolve()
    src = Path(src).resolve()
    clip = clips[src.name]
    env, gpu, node = environment(route, 'default', driver)
    device = f'/dev/dri/renderD{node}'
    for option in ('NV_TEST_PADDED', 'NV_TEST_MAX_DELTA', 'NV_TEST_REPORT_MISMATCHES',
                   'NV_TEST_VP9_SINGLE_CONTEXT', 'NV_TEST_VP9_PENDING', 'NV_TEST_SEPARATE'):
        env.pop(option, None)
    check_profile(env, device, src)
    env.update(NV_TEST_DRM=device, NV_TEST_VIDEO=f'{clip.size}x{clip.frames}', NV_TEST_FORMAT=clip.fmt)
    if mode.endswith('split'):
        env['NVD_SPLIT_PLANES'] = '1'
    if mode == 'single' or mode.startswith('pending'):
        env['NV_TEST_VP9_' + ('SINGLE_CONTEXT' if mode == 'single' else 'PENDING')] = '1'
    if mode in ('padded', 'mixed'):
        env['NV_TEST_PADDED'] = mode
    if src.suffix == '.m4v':
        env['NV_TEST_MAX_DELTA'] = '3'

    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-abort_on', 'empty_output', '-filter_threads', '1',
           '-init_hw_device', f'drm=out:{device}', '-filter_hw_device', 'out', '-reinit_filter', '0',
           '-hwaccel', 'vaapi', '-hwaccel_device', device, '-hwaccel_output_format', 'vaapi',
           '-i', src, '-map', '0:v:0', '-noautoscale', '-fps_mode', 'passthrough']
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / 'output.raw'
        download = mode.startswith(('image', 'import'))
        if download:
            if mode.startswith('import'):
                env.update(LD_PRELOAD=str(driver.parent / 'libva-import-client.so'),
                           NV_TEST_IMPORT='gbm' if mode == 'import-gbm' else 'export')
                if mode == 'import-separate':
                    env['NV_TEST_SEPARATE'] = '1'
            cmd += ['-vf', 'format=vaapi,hwdownload,format=' + PIXELS[clip.fmt], '-f', 'rawvideo', output]
        else:
            if mode != 'export':
                env.update(LD_PRELOAD=str(driver.parent / 'libva-mpeg2-egl.so'), NV_TEST_REFERENCE=str(ref))
            cmd += ['-vf', 'format=vaapi,hwmap=mode=read,format=drm_prime', '-f', 'null', '-']

        print(src.name, hashlib.sha256(src.read_bytes()).hexdigest(), mode, route, flush=True)
        result = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        log = result.stdout
        try:
            result.check_returncode()
            verify(log, gpu, node, clip.frames if mode == 'export' else 0)
            if mode.startswith('pending') and 'retiring foreign writer' not in log:
                raise RuntimeError('Pending writer path was not exercised')
            if mode.startswith('import'):
                method = env['NV_TEST_IMPORT']
                if not re.search(rf'^Imported [1-9]\d* surfaces via {method}$', log, re.MULTILINE):
                    raise RuntimeError(f'No successful {method} surface import observed')
            if download:
                if not filecmp.cmp(output, ref, shallow=False):
                    raise RuntimeError(f'{src.name}: downloaded frames differ from {ref}')
            elif mode != 'export' and f'Matched {clip.frames} {clip.fmt.upper()} frames' not in log.splitlines():
                raise RuntimeError('Missing complete EGL comparison')
        except Exception:
            print(log)
            raise
        for line in log.splitlines():
            if line.startswith(('EGL renderer', 'Matched ')) or 'retiring foreign writer' in line:
                print(line)


if __name__ == '__main__':
    run(*sys.argv[1:])
