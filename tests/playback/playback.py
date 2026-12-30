"""Run one Meson playback case with the in-tree VA module."""
import base64
from contextlib import contextmanager
import html
import os
from pathlib import Path
import re
import secrets
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SAMPLES = Path('tests/fixtures')
VIDEO = re.compile(r'(mpeg2|mpeg4|h263|vc1|wmv3|h264|hevc|vp8|vp9|av1)-[\w-]+'
                   r'\.(ts|m2v|m4v|vc1|h264|hevc|bit|ivf|mp4|webm|avi|3gp|rcv)')
SUBMISSION = re.compile(r'vaEndPicture context 0x[\da-f]+ -> 0 \(decode (\d+), DRM (\d+)\)')

# VAProfile values from va.h. Keep the name for the skip diagnostic.
PROFILES = {
    0: 'VAProfileMPEG2Simple', 1: 'VAProfileMPEG2Main',
    2: 'VAProfileMPEG4Simple', 3: 'VAProfileMPEG4AdvancedSimple',
    4: 'VAProfileMPEG4Main', 6: 'VAProfileH264Main', 7: 'VAProfileH264High',
    8: 'VAProfileVC1Simple', 9: 'VAProfileVC1Main', 10: 'VAProfileVC1Advanced',
    11: 'VAProfileH263Baseline', 13: 'VAProfileH264ConstrainedBaseline',
    14: 'VAProfileVP8Version0_3', 17: 'VAProfileHEVCMain',
    18: 'VAProfileHEVCMain10', 19: 'VAProfileVP9Profile0',
    20: 'VAProfileVP9Profile1', 21: 'VAProfileVP9Profile2',
    22: 'VAProfileVP9Profile3', 23: 'VAProfileHEVCMain12',
    24: 'VAProfileHEVCMain422_10', 25: 'VAProfileHEVCMain422_12',
    26: 'VAProfileHEVCMain444', 27: 'VAProfileHEVCMain444_10',
    28: 'VAProfileHEVCMain444_12', 32: 'VAProfileAV1Profile0',
    33: 'VAProfileAV1Profile1', 36: 'VAProfileH264High10',
    39: 'VAProfileAV1Profile2', 40: 'VAProfileH264High422',
}

VA_QUERY = r'''import ctypes, os, sys
va = ctypes.CDLL('libva.so.2')
va_drm = ctypes.CDLL('libva-drm.so.2')
va_drm.vaGetDisplayDRM.argtypes = [ctypes.c_int]
va_drm.vaGetDisplayDRM.restype = ctypes.c_void_p
va.vaInitialize.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int),
                            ctypes.POINTER(ctypes.c_int)]
va.vaInitialize.restype = ctypes.c_int
va.vaQueryConfigProfiles.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int),
                                     ctypes.POINTER(ctypes.c_int)]
va.vaQueryConfigProfiles.restype = ctypes.c_int
va.vaTerminate.argtypes = [ctypes.c_void_p]
va.vaTerminate.restype = ctypes.c_int
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CLOEXEC)
dpy = va_drm.vaGetDisplayDRM(fd)
if not dpy:
    sys.exit(2)
major = ctypes.c_int()
minor = ctypes.c_int()
if va.vaInitialize(dpy, ctypes.byref(major), ctypes.byref(minor)):
    sys.exit(3)
profiles = (ctypes.c_int * 64)()
count = ctypes.c_int(64)
if va.vaQueryConfigProfiles(dpy, profiles, ctypes.byref(count)):
    sys.exit(4)
print(' '.join(str(profiles[i]) for i in range(count.value)))
va.vaTerminate(dpy)
os.close(fd)
'''


def inventory(build):
    videos = {}
    # Old prepared directories may coexist with the new Meson outputs.
    # Prefer declared outputs over stale copies with the same filename.
    generated = (build / SAMPLES, build / 'tests/playback')
    for directory in (*generated, build / 'va-samples', build / 'codec-test/videos'):
        if not directory.is_dir():
            continue
        for path in directory.iterdir():
            if VIDEO.fullmatch(path.name) and path.is_file():
                if path.name in videos:
                    if directory not in generated and videos[path.name].parent == build / 'tests/playback':
                        continue
                    raise ValueError(f'Duplicate playback sample {path.name}')
                videos[path.name] = path
    return videos


def va_profile(stream):
    codec = stream.get('codec_name')
    profile = stream.get('profile', '')
    pix_fmt = stream.get('pix_fmt', '')
    profiles = {
        'mpeg2video': {'Simple': 0, 'Main': 1},
        'mpeg4': {'Simple Profile': 2, 'Simple': 2, 'Advanced Simple Profile': 3,
                  'Advanced Simple': 3, 'Main': 4},
        'vc1': {'Simple': 8, 'Main': 9, 'Advanced': 10},
        'wmv3': {'Simple': 8, 'Main': 9, 'Advanced': 10},
        'h264': {'Constrained Baseline': 13, 'Baseline': 13, 'Main': 6, 'High': 7,
                 'High 10': 36, 'High 4:2:2': 40},
        'vp9': {'Profile 0': 19, 'Profile 1': 20, 'Profile 2': 21, 'Profile 3': 22},
        'av1': {'Main': 32, 'High': 33, 'Professional': 39},
    }
    if codec == 'h263':
        return 11
    if codec == 'vp8':
        return 14
    if codec == 'hevc':
        pix_fmts = {
            'yuv420p': 17, 'yuv420p10le': 18, 'yuv420p12le': 23,
            'yuv422p': 24, 'yuv422p10le': 24, 'yuv422p12le': 25,
            'yuv444p': 26, 'yuv444p10le': 27, 'yuv444p12le': 28,
        }
        return pix_fmts.get(pix_fmt)
    if codec not in profiles:
        return None
    return profiles[codec].get(profile)


def sample_profile(sample):
    ffprobe = shutil.which('ffprobe')
    if not ffprobe:
        return None
    try:
        result = subprocess.run(
            [ffprobe, '-v', 'error', '-select_streams', 'v:0',
             '-show_entries', 'stream=codec_name,profile,pix_fmt',
             '-of', 'default=nw=1:nk=0', str(sample)],
            capture_output=True, text=True, timeout=15, check=True)
    except (OSError, subprocess.SubprocessError):
        return None
    stream = {}
    for line in result.stdout.splitlines():
        key, sep, value = line.partition('=')
        if sep:
            stream[key] = value
    return va_profile(stream)


def driver_profiles(env, device):
    try:
        result = subprocess.run(
            [sys.executable, '-c', VA_QUERY, device], env=env,
            capture_output=True, text=True, timeout=15)
    except (OSError, subprocess.SubprocessError):
        return None
    if result.returncode:
        return None
    try:
        return {int(value) for value in result.stdout.split()}
    except ValueError:
        return None


def unsupported_profile(env, device, sample):
    profile = sample_profile(sample)
    if profile is None:
        return None
    supported = driver_profiles(env, device)
    if supported is None or profile in supported:
        return None
    return PROFILES.get(profile, str(profile))


def skip(reason):
    print(reason)
    sys.exit(77)


def program(*names):
    for name in names:
        path = shutil.which(name)
        if path:
            return path
    skip(f'Missing application: {names[0]}')


def environment(route, variant, driver):
    if not re.fullmatch(r'(auto|0|[1-9]\d*)@[1-9]\d*', route):
        raise ValueError(f'Invalid GPU route {route}')
    gpu, node = route.split('@')
    env = os.environ.copy()
    for key in ['NVD_GPU', 'NVD_SPLIT_PLANES']:
        env.pop(key, None)
    env.update(LIBVA_DRIVER_NAME='nvidia', LIBVA_DRIVERS_PATH=str(driver.parent),
               NVD_LOG='debug', GST_VA_ALL_DRIVERS='1')
    if gpu != 'auto':
        env['NVD_GPU'] = gpu
    label, *settings = variant.split('+')
    if not re.fullmatch(r'[\w-]+', label):
        raise ValueError(f'Invalid variant name {label}')
    for setting in settings:
        key, sep, value = setting.partition('=')
        if not sep or not re.fullmatch(r'[A-Za-z_]\w*', key) or key in (
                'LIBVA_DRIVER_NAME', 'LIBVA_DRIVERS_PATH', 'NVD_LOG', 'NVD_GPU'):
            raise ValueError(f'Invalid or reserved setting {key}')
        env[key] = value
    return env, gpu, node


def verify(log, gpu, node, minimum_frames=0):
    if ':FATAL:' in log or 'GPU process exited unexpectedly' in log:
        raise RuntimeError('Fatal client error or GPU process crash during playback')
    if '[GFX1-]: Detect DeviceReset' in log:
        raise RuntimeError('Firefox reported a graphics device reset during playback')
    if 'CreateImageVAAPI(): failed to get VideoFrameSurface' in log:
        raise RuntimeError('Firefox failed to create a VA video frame surface')
    submissions = SUBMISSION.findall(log)
    if not submissions:
        raise RuntimeError('No successful driver submissions observed (software fallback or missing diagnostics)')
    if len(submissions) < minimum_frames:
        raise RuntimeError(f'Only {len(submissions)} VA submissions for {minimum_frames} frames '
                           '(possible software fallback)')
    for actual, drm in set(submissions):
        if drm != node or gpu not in ('auto', actual):
            raise RuntimeError(f'Unexpected route {actual}@{drm}, requested {gpu}@{node}')
    print(f'{len(submissions)} VA submissions on {submissions[0][0]}@{node}')


def ffmpeg(sample, codec, device):
    # FFmpeg 8.1 can feed software frames to hwmap after falling back
    # (e.g. H.264 High 4:2:2). Require VA frames before DRM export.
    # Keep frames at their decoded size. Automatic scaling cannot consume
    # DRM PRIME when a stream changes resolution.
    decoder = {'mpeg2': 'mpeg2video'}.get(codec, codec)
    return [program('ffmpeg'), '-nostdin', '-v', 'error', '-xerror', '-abort_on', 'empty_output',
            '-init_hw_device', f'drm=out:{device}', '-filter_hw_device', 'out',
            '-hwaccel', 'vaapi', '-hwaccel_device', device, '-hwaccel_output_format', 'vaapi',
            '-c:v', decoder, '-i', str(sample), '-an', '-noautoscale',
            '-vf', 'format=vaapi,hwmap=mode=read,format=drm_prime', '-fps_mode', 'passthrough', '-f', 'null', '-']


def gstreamer(sample, codec, device, env, tmp):
    # GStreamer caches the devices and profiles discovered at plugin registration.
    env['GST_REGISTRY'] = str(tmp / 'registry.bin')
    env['LC_ALL'] = 'C'
    inspect = program('gst-inspect-1.0')
    def query(name):
        return subprocess.run([inspect, name], env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL, text=True, timeout=20, check=True).stdout

    name = 'h265' if codec == 'hevc' else codec
    factories = re.findall(rf'^\s*(va\w*{name}dec):', query('va'), re.M)
    for factory in factories:
        if re.search(r'device-path\s+:.*?Default: "' + re.escape(device) + '"',
                     query(factory), re.S):
            break
    else:
        raise RuntimeError(f'No GStreamer VA {codec} decoder for {device}, found {factories}')
    demux = {'.mp4': 'qtdemux', '.webm': 'matroskademux', '.ts': 'tsdemux', '.ivf': 'ivfparse'}
    parser = {'mpeg2': 'mpegvideoparse', 'h264': 'h264parse', 'hevc': 'h265parse',
              'av1': 'av1parse', 'vp9': 'vp9parse'}
    stages = []
    for stage in (demux.get(sample.suffix), parser.get(codec)):
        if stage:
            stages.extend([stage, '!'])
    return [program('gst-launch-1.0'), '-v', 'filesrc', f'location={sample}', '!',
            *stages, factory, '!', 'video/x-raw(memory:DMABuf)', '!',
            'fakevideosink', 'sync=false', 'silent=false']


def browser_media(sample, codec, tmp):
    if sample.suffix in ('.mp4', '.webm'):
        data = base64.b64encode(sample.read_bytes()).decode('ascii')
        return f'data:video/{sample.suffix[1:]};base64,{data}'
    webm = codec in ('vp8', 'vp9', 'av1')
    output = tmp / ('clip.webm' if webm else 'clip.mp4')
    tag = ['-tag:v', 'hvc1'] if codec == 'hevc' else []
    # Negative timestamps on raw AVC/HEVC can trim initial frames via MP4 edit lists.
    timing = [] if webm else ['-avoid_negative_ts', 'make_zero']
    subprocess.run([program('ffmpeg'), '-nostdin', '-v', 'error', '-xerror', '-i', str(sample),
                    '-c:v', 'copy', *tag, *timing, str(output)], timeout=15, check=True)
    data = base64.b64encode(output.read_bytes()).decode('ascii')
    return f'data:video/{output.suffix[1:]};base64,{data}'


def chrome_flags(env):
    # Keep in sync with README.md, "Chrome and Chromium setup".
    features = ('AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,'
                'VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks')
    if not env.get('WAYLAND_DISPLAY'):
        return ['--enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,' + features]

    flags = ['--ozone-platform=wayland', '--use-gl=angle', '--use-angle=gl',
             '--disable-features=Vulkan', '--enable-features=' + features]
    if env.get('NV_TEST_DISABLE_GPU_SANDBOX') == '1':
        flags.append('--disable-gpu-sandbox')
    return flags


def browser_page(name, media):
    title = html.escape(name)
    return (f'<!doctype html><title>{title}</title>'
            f'<div style="position:fixed;z-index:1;padding:4px;background:#000;color:#fff">'
            f'{title}</div>'
            '<video muted playsinline></video><script>\n'
            "    const v = document.querySelector('video');\n"
            "    const report = msg => fetch('/' + msg);\n"
            "    v.onended = () => report('ended/' + v.getVideoPlaybackQuality().totalVideoFrames);\n"
            "    v.onerror = () => report('error/' + v.error.code);\n"
            f"    v.src = '{media}';\n"
            "    v.play().catch(e => report('error/' + e.name));\n"
            '</script>').encode()


def stop_process(proc):
    if proc.poll() is None:
        os.killpg(proc.pid, signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            proc.wait()


def egl_vendor_env(vendor):
    for directory in ('/etc/glvnd/egl_vendor.d', '/usr/share/glvnd/egl_vendor.d'):
        manifest = next(Path(directory).glob(f'*{vendor}.json'), None)
        if manifest:
            return {'__EGL_VENDOR_LIBRARY_FILENAMES': str(manifest)}
    return {}


def weston_gpu_env(device, drm=Path('/sys/class/drm')):
    # Headless Weston uses surfaceless EGL. --drm-device belongs to the KMS backend.
    gpu = (drm / Path(device).name / 'device').resolve(strict=True)
    nvidia = (gpu / 'vendor').read_text().strip() == '0x10de'
    settings = egl_vendor_env('nvidia' if nvidia else 'mesa')
    # On mixed Intel/NVIDIA systems DRI_PRIME can make Mesa report the
    # other GPU's render node even though the GL renderer is Intel.
    if not nvidia and any(path.read_text().strip() != '0x10de' and path.parent.resolve() != gpu
                          for path in drm.glob('renderD*/device/vendor')):
        settings['DRI_PRIME'] = 'pci-' + gpu.name.replace(':', '_').replace('.', '_')
    return settings


def check_weston_gpu(device, log, pid):
    if re.search(r'GL renderer:.*(llvmpipe|softpipe|swrast)', log, re.I):
        raise RuntimeError(f'Weston selected software rendering for {device}')
    match = re.search(r'Using rendering device: (\S+)', log)
    if match:
        actual = match[1]
    else:
        # NVIDIA 580 may omit the rendering device in Weston's GL startup log.
        nodes = set()
        for fd in Path(f'/proc/{pid}/fd').iterdir():
            try:
                target = os.readlink(fd)
            except FileNotFoundError:
                continue
            if target.startswith('/dev/dri/renderD'):
                nodes.add(target)
        if len(nodes) != 1 or 'GL renderer:' not in log:
            raise RuntimeError(f'Cannot verify Weston GPU for {device}, open nodes: {sorted(nodes)}')
        actual = nodes.pop()
        print(f'Weston open render node: {actual}')
    if actual != device:
        raise RuntimeError(f'Weston selected {actual}, requested {device}')


def xorg_bus_id(gpu):
    domain, bus, slot, function = (int(part, 16) for part in re.split('[:.]', gpu.name))
    return f'PCI:{bus}' + (f'@{domain}' if domain else '') + f':{slot}:{function}'


@contextmanager
def xorg_display(env, tmp, gpu):
    # Run the server directly as the test user, without Xorg.wrap or a VT switch.
    server = program('/usr/libexec/Xorg', '/usr/lib/xorg/Xorg', 'Xorg')
    bus = xorg_bus_id(gpu)
    config = tmp / 'xorg.conf'
    config.write_text(f'''Section "ServerFlags"
    Option "AutoAddDevices" "false"
    Option "AutoEnableDevices" "false"
    Option "AutoAddGPU" "false"
    Option "AutoBindGPU" "false"
    Option "AllowMouseOpenFail" "true"
EndSection
Section "Device"
    Identifier "testgpu"
    Driver "nvidia"
    BusID "{bus}"
    Option "UseDisplayDevice" "None"
    Option "AllowEmptyInitialConfiguration" "true"
    Option "ProbeAllGpus" "false"
EndSection
Section "Screen"
    Identifier "screen"
    Device "testgpu"
    DefaultDepth 24
    SubSection "Display"
        Depth 24
        Virtual 1280 720
    EndSubSection
EndSection
''')
    auth = tmp / 'Xauthority'
    auth.touch(mode=0o600)
    cookie = secrets.token_hex(16)

    def authorize(display):
        subprocess.run([program('xauth'), '-f', str(auth), 'source', '-'],
                       input=f'add {display} . {cookie}\n', text=True, check=True, timeout=5)

    # Xorg loads the cookie before -displayfd reports the allocated display.
    # Only the client needs the actual display number in its authority entry.
    authorize(':0')
    path = tmp / 'Xorg.log'
    cmd = [server, '-auth', str(auth), '-nolisten', 'tcp', '-noreset', '-novtswitch', '-verbose', '0',
           '-sharevts', '-seat', 'nv-test', '-isolateDevice', bus,
           '-config', str(config), '-logfile', str(path), '-displayfd', '1']
    stderr_path = tmp / 'Xorg.stderr'
    with (stderr_path.open('wb') as errors,
          subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=errors, start_new_session=True) as proc):
        try:
            if not select.select([proc.stdout], [], [], 10)[0]:
                raise RuntimeError(f'Xorg startup timed out on {bus}')
            number = proc.stdout.readline().strip()
            if not number.isdigit() or proc.poll() is not None:
                raise RuntimeError(f'Xorg failed to start on {bus}')
            display = ':' + number.decode('ascii')
            authorize(display)
            for key in ('WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'MOZ_HEADLESS', 'DRI_PRIME'):
                env.pop(key, None)
            env.update(DISPLAY=display, XAUTHORITY=str(auth), GDK_BACKEND='x11',
                       MOZ_ENABLE_WAYLAND='0', MOZ_X11_EGL='1', **egl_vendor_env('nvidia'))
            print(f'Xorg {display} on {bus}', flush=True)
            yield
            if proc.poll() is not None:
                raise RuntimeError(f'Xorg exited during playback (status {proc.returncode})')
        finally:
            stop_process(proc)
            # Xorg also writes the kernel command line to stderr at verbosity 0.
            diagnostics = path if path.exists() else stderr_path
            for line in diagnostics.read_text(errors='replace').splitlines():
                if 'Kernel command line:' in line:
                    continue
                if diagnostics == stderr_path or 'NVIDIA(0)' in line or '(EE)' in line or 'Fatal server error' in line:
                    print(line)


@contextmanager
def browser_display(env, tmp, device):
    if env.get('NV_TEST_XORG') == '1':
        gpu = (Path('/sys/class/drm') / Path(device).name / 'device').resolve(strict=True)
        if (gpu / 'vendor').read_text().strip() == '0x10de':
            with xorg_display(env, tmp, gpu):
                yield
            return
    if env.get('NV_TEST_HEADLESS') != '1' and (env.get('DISPLAY') or env.get('WAYLAND_DISPLAY')):
        yield
        return
    weston = shutil.which('weston')
    if not weston:
        skip('Headless browser tests require Weston')
    runtime = tmp / 'wayland'
    runtime.mkdir(mode=0o700)
    socket = 'wayland-test'
    log_path = tmp / 'weston.log'
    for key in ('DISPLAY', 'WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'MOZ_HEADLESS'):
        env.pop(key, None)
    env['XDG_RUNTIME_DIR'] = str(runtime)
    child_env = env.copy()
    child_env.pop('DRI_PRIME', None)
    child_env.update(weston_gpu_env(device))
    cmd = [weston, '--backend=headless', '--renderer=gl', '--socket', socket,
           '--width=1280', '--height=720', '--no-config', '--idle-time=0']
    help_text = subprocess.run([weston, '--help'], capture_output=True, text=True, timeout=5)
    if '--fake-seat' in help_text.stdout + help_text.stderr:
        cmd.append('--fake-seat')
    with open(log_path, 'wb') as log:
        proc = subprocess.Popen(cmd, env=child_env, stdin=subprocess.DEVNULL,
                                stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            deadline = time.monotonic() + 10
            while proc.poll() is None and time.monotonic() < deadline:
                if (runtime / socket).is_socket():
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError(f'Headless Weston failed to start (status {proc.poll()})')
            check_weston_gpu(device, log_path.read_text(errors='replace'), proc.pid)
            env.update(WAYLAND_DISPLAY=socket, MOZ_ENABLE_WAYLAND='1', GDK_BACKEND='wayland')
            yield
            if proc.poll() is not None:
                raise RuntimeError(f'Weston exited during playback (status {proc.returncode})')
        finally:
            stop_process(proc)
            print(log_path.read_text(errors='replace'))


def browser(app, sample, codec, device, env, tmp, log, name):
    if not (env.get('DISPLAY') or env.get('WAYLAND_DISPLAY')):
        skip('Browser tests require a desktop session')
    profile = tmp / 'profile'
    profile.mkdir()
    if app == 'firefox':
        env['MOZ_DRM_DEVICE'] = device
        env.setdefault('MOZ_DISABLE_RDD_SANDBOX', '1')
        prefs = ['media.ffmpeg.vaapi.enabled', 'media.hardware-video-decoding.force-enabled']
        if env.get('NV_TEST_XORG') == '1' and env.get('GDK_BACKEND') == 'x11':
            prefs.append('widget.dmabuf.force-enabled')
        (profile / 'user.js').write_text(''.join(f'user_pref("{key}", true);\n' for key in prefs))
        cmd = [program('firefox'), '-no-remote', '-profile', str(profile)]
    else:
        cmd = [program('google-chrome', 'chromium', 'chromium-browser'),
               f'--user-data-dir={profile}', '--no-first-run', '--no-default-browser-check',
               *chrome_flags(env),
               f'--render-node-override={device}']

    # Small, self-contained clips avoid HTTP range handling and filesystem access.
    media = browser_media(sample, codec, tmp)
    page = browser_page(name, media)

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == '/':
                self.send_response(200)
                self.send_header('Content-Type', 'text/html')
                self.send_header('Content-Length', str(len(page)))
                self.end_headers()
                self.wfile.write(page)
            else:
                if self.path.startswith(('/ended/', '/error/')):
                    self.server.result = self.path
                self.send_response(204)
                self.end_headers()

    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        server.result = None
        server.timeout = 0.25
        cmd.append(f'http://127.0.0.1:{server.server_port}/')
        proc = subprocess.Popen(cmd, env=env, stdout=log, stderr=log, start_new_session=True)
        try:
            deadline = time.monotonic() + 40
            while not server.result and proc.poll() is None and time.monotonic() < deadline:
                server.handle_request()
            if not re.fullmatch(r'/ended/[1-9]\d*', server.result or ''):
                raise RuntimeError(f'Browser playback failed: {server.result or "exit or timeout"}')
            print(server.result)
            return int(server.result.rsplit('/', 1)[1])
        finally:
            stop_process(proc)


def main(app, route, variant, filename, module, generated=None):
    driver = Path(module)
    env, gpu, node = environment(route, variant, driver)
    if app == 'chrome' and env.get('NVD_SPLIT_PLANES') == '1':
        skip('Chrome and Chromium require single-object export in playback tests')
    device = f'/dev/dri/renderD{node}'
    match = VIDEO.fullmatch(filename)
    if not match:
        raise ValueError(f'Unknown sample video {filename}')
    codec = match[1]
    sample = Path(generated).resolve() if generated else inventory(driver.parent).get(filename)
    if sample is None:
        raise RuntimeError(f'Missing {filename}, build playback-samples first')
    if codec in ('mpeg4', 'h263', 'vc1', 'wmv3') and app != 'ffmpeg':
        skip(f'No {app} adapter for {codec}')
    if codec == 'mpeg2' and app in ('firefox', 'chrome'):
        skip('No browser adapter for MPEG-2')
    if not Path(device).exists():
        skip(f'Missing {device}')
    missing = unsupported_profile(env, device, sample)
    if missing:
        skip(f'Driver does not advertise {missing}')
    print(app, route, variant, filename, flush=True)
    test_name = '-'.join([app, route, variant.split('+')[0], filename])
    with tempfile.TemporaryDirectory() as directory, tempfile.TemporaryFile() as log:
        tmp = Path(directory)
        minimum_frames = 0
        try:
            if app in ('chrome', 'firefox'):
                with browser_display(env, tmp, device):
                    frames = browser(app, sample, codec, device, env, tmp, log, test_name)
                    # Firefox can restart in software after the first VA picture.
                    # AVC/HEVC need at least one submission per displayed frame.
                    if app == 'firefox' and codec in ('h264', 'hevc'):
                        minimum_frames = frames
            else:
                cmd = (ffmpeg(sample, codec, device) if app == 'ffmpeg' else
                       gstreamer(sample, codec, device, env, tmp))
                subprocess.run(cmd, env=env, stdout=log, stderr=log, timeout=40, check=True)
        finally:
            log.seek(0)
            output = log.read().decode(errors='replace')
            print(output)
        if app == 'gstreamer' and 'last-message = chain' not in output:
            raise RuntimeError('No decoded buffers reached the GStreamer sink')
        verify(output, gpu, node, minimum_frames)


if __name__ == '__main__':
    if sys.argv[1:2] == ['--list']:
        build = Path(sys.argv[2]) if len(sys.argv) > 2 else Path('build')
        for name in sorted(inventory(build)):
            print(name)
    else:
        main(*sys.argv[1:])
