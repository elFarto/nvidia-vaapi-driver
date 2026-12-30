"""Hardware-independent checks for the playback matrix."""
from pathlib import Path
import os
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from playback import (browser_display, browser_media, browser_page, chrome_flags,
                      environment, ffmpeg, gstreamer, inventory, main, unsupported_profile, va_profile,
                      check_weston_gpu, verify, weston_gpu_env, xorg_bus_id, xorg_display)


class Playback(unittest.TestCase):
    module = Path('/build/nvidia_drv_video.so')
    success = 'nv-va: debug: nv_va_end_picture: vaEndPicture context 0x1a -> 0 (decode 1, DRM 129)'

    def test_inventory(self):
        with TemporaryDirectory() as directory:
            build = Path(directory)
            compat = build / 'compat'
            va = build / 'va-samples'
            web = build / 'codec-test/videos'
            for folder in (compat, va, web):
                folder.mkdir(parents=True)
            inputs = [compat / 'av1-key.ivf', va / 'h263-va-short-0.avi',
                      va / 'wmv3-va-SMM0015.rcv', web / 'h264-high.mp4',
                      web / 'vp8-8.webm', web / 'h263-baseline.3gp']
            for path in inputs + [compat / 'mpeg1-ipb.ts', compat / 'av1-key.raw', va / 'h264-va-test.nv12']:
                path.touch()
            with patch('playback.SAMPLES', compat):
                self.assertEqual(inventory(build), {path.name: path for path in inputs})
                (va / 'av1-key.ivf').touch()
                with self.assertRaises(ValueError):
                    inventory(build)

    @patch('playback.program', return_value='ffmpeg')
    def test_ffmpeg_requires_va_frames(self, _program):
        cmd = ffmpeg(Path('h264-high422.mp4'), 'h264', '/dev/dri/renderD128')
        self.assertEqual(cmd[cmd.index('-vf') + 1], 'format=vaapi,hwmap=mode=read,format=drm_prime')
        self.assertIn('-noautoscale', cmd)

    @patch('playback.program', side_effect=lambda name: name)
    @patch('playback.subprocess.run')
    def test_gstreamer_requires_dmabuf(self, inspect, _program):
        device = '/dev/dri/renderD128'
        inspect.side_effect = [
            unittest.mock.Mock(stdout='  vah264dec: VA-API H.264 Decoder'),
            unittest.mock.Mock(stdout=f'device-path : DRM device\n  Default: "{device}"'),
        ]
        cmd = gstreamer(Path('h264-high.mp4'), 'h264', device, {}, Path('/tmp'))
        self.assertEqual(cmd[cmd.index('vah264dec'):], [
            'vah264dec', '!', 'video/x-raw(memory:DMABuf)', '!',
            'fakevideosink', 'sync=false', 'silent=false'])

    def test_browser_containers(self):
        with TemporaryDirectory() as directory:
            for codec, ext in [('h264', 'mp4'), ('vp8', 'webm')]:
                sample = Path(directory) / f'{codec}-test.{ext}'
                sample.write_bytes(b'abc')
                self.assertEqual(browser_media(sample, codec, Path(directory)), f'data:video/{ext};base64,YWJj')

    @patch('playback.program', return_value='ffmpeg')
    @patch('playback.subprocess.run')
    def test_browser_remux_timestamps(self, run, _program):
        with TemporaryDirectory() as directory:
            tmp = Path(directory)
            for codec, ext in [('h264', 'mp4'), ('hevc', 'mp4'), ('vp9', 'webm')]:
                (tmp / f'clip.{ext}').write_bytes(b'abc')
                browser_media(tmp / 'sample', codec, tmp)
                args = run.call_args.args[0]
                if ext == 'mp4':
                    self.assertEqual(args[-3:-1], ['-avoid_negative_ts', 'make_zero'])
                else:
                    self.assertNotIn('-avoid_negative_ts', args)

    def test_browser_display_existing_desktop(self):
        env = {'DISPLAY': ':0'}
        with TemporaryDirectory() as directory:
            with patch('playback.shutil.which') as which:
                with browser_display(env, Path(directory), '/dev/dri/renderD128'):
                    self.assertEqual(env, {'DISPLAY': ':0'})
                which.assert_not_called()

    def test_xorg_bus_id(self):
        self.assertEqual(xorg_bus_id(Path('0000:0a:1b.2')), 'PCI:10:27:2')
        self.assertEqual(xorg_bus_id(Path('0001:02:00.0')), 'PCI:2@1:0:0')

    @patch('playback.stop_process')
    @patch('playback.select.select', return_value=([1], [], []))
    @patch('playback.subprocess.Popen')
    @patch('playback.subprocess.run')
    @patch('playback.program', side_effect=lambda name, *args: name)
    @patch('playback.egl_vendor_env', return_value={'__EGL_VENDOR_LIBRARY_FILENAMES': 'nvidia.json'})
    def test_xorg_display(self, _vendor, _program, run, popen, _select, stop):
        proc = popen.return_value.__enter__.return_value
        proc.stdout.readline.return_value = b'93\n'
        proc.poll.return_value = None
        env = dict(DISPLAY=':0', WAYLAND_DISPLAY='wayland-0', MOZ_HEADLESS='1')
        with TemporaryDirectory() as directory, patch('builtins.print') as output:
            tmp = Path(directory)
            with xorg_display(env, tmp, Path('0000:02:00.0')):
                errors = popen.call_args.kwargs['stderr']
                errors.write(b'Kernel command line: private\nFatal server error: test\n')
                errors.flush()
                cmd = popen.call_args.args[0]
                self.assertIn('-novtswitch', cmd)
                self.assertIn('-sharevts', cmd)
                self.assertEqual(cmd[cmd.index('-isolateDevice') + 1], 'PCI:2:0:0')
                self.assertIn('BusID "PCI:2:0:0"', (tmp / 'xorg.conf').read_text())
                self.assertIn('add :93 ', run.call_args.kwargs['input'])
                self.assertEqual(env['DISPLAY'], ':93')
                self.assertEqual(env['MOZ_X11_EGL'], '1')
                self.assertEqual(env['__EGL_VENDOR_LIBRARY_FILENAMES'], 'nvidia.json')
                self.assertNotIn('WAYLAND_DISPLAY', env)
                self.assertNotIn('MOZ_HEADLESS', env)
        output.assert_any_call('Fatal server error: test')
        self.assertNotIn('private', str(output.call_args_list))
        stop.assert_called_once_with(proc)

    @patch('playback.shutil.which', return_value=None)
    def test_browser_display_requires_weston_without_desktop(self, _which):
        env = {}
        with TemporaryDirectory() as directory:
            with self.assertRaises(SystemExit) as result:
                with browser_display(env, Path(directory), '/dev/dri/renderD128'):
                    pass
        self.assertEqual(result.exception.code, 77)

    def test_weston_mesa_selection(self):
        with TemporaryDirectory() as directory:
            drm = Path(directory)
            for node, vendor in [('renderD128', '0x8086'), ('renderD129', '0x10de')]:
                gpu = drm / ('0000:00:02.0' if node == 'renderD128' else '0000:01:00.0')
                gpu.mkdir()
                (gpu / 'vendor').write_text(vendor)
                (drm / node).mkdir()
                (drm / node / 'device').symlink_to(gpu)
            device = '/dev/dri/renderD128'
            self.assertNotIn('DRI_PRIME', weston_gpu_env(device, drm))
            (drm / 'renderD129/device/vendor').write_text('0x1002')
            self.assertEqual(weston_gpu_env(device, drm)['DRI_PRIME'], 'pci-0000_00_02_0')

    def test_weston_device_check(self):
        device = '/dev/dri/renderD129'
        with self.assertRaisesRegex(RuntimeError, 'selected /dev/dri/renderD128'):
            check_weston_gpu(device, 'Using rendering device: /dev/dri/renderD128', 1)
        with self.assertRaisesRegex(RuntimeError, 'software rendering'):
            check_weston_gpu(device, 'GL renderer: llvmpipe', 1)
        with patch.object(Path, 'iterdir', return_value=['a', 'b']):
            with patch('playback.os.readlink', side_effect=[device, '/dev/nvidia0']):
                check_weston_gpu(device, 'GL renderer: NVIDIA', 1)
            with patch('playback.os.readlink', side_effect=[device, '/dev/dri/renderD128']):
                with self.assertRaisesRegex(RuntimeError, 'Cannot verify'):
                    check_weston_gpu(device, 'GL renderer: NVIDIA', 1)

    @patch('playback.stop_process')
    @patch('playback.subprocess.Popen')
    @patch('playback.subprocess.run')
    @patch('playback.shutil.which', return_value='/usr/bin/weston')
    @patch('playback.weston_gpu_env', return_value={'DRI_PRIME': 'pci-0000_00_02_0'})
    @patch.object(Path, 'is_socket', return_value=True)
    def test_forced_weston(self, _socket, _gpu, _which, run, popen, stop):
        env = dict(DISPLAY=':0', WAYLAND_DISPLAY='desktop', NV_TEST_HEADLESS='1')
        run.return_value.stdout = '--fake-seat'
        run.return_value.stderr = ''
        popen.return_value.poll.return_value = None
        with TemporaryDirectory() as directory, patch.object(Path, 'read_text',
                return_value='Using rendering device: /dev/dri/renderD128'):
            with browser_display(env, Path(directory), '/dev/dri/renderD128'):
                self.assertNotIn('DISPLAY', env)
                self.assertEqual(env['WAYLAND_DISPLAY'], 'wayland-test')
                self.assertNotIn('DRI_PRIME', env)
                self.assertEqual(popen.call_args.kwargs['env']['DRI_PRIME'], 'pci-0000_00_02_0')
                for arg in ('--width=1280', '--height=720', '--fake-seat'):
                    self.assertIn(arg, popen.call_args.args[0])
        stop.assert_called_once_with(popen.return_value)

    def test_browser_page_names_test(self):
        page = browser_page('firefox-0@129-default-h264<ip>.h264', 'data:video/mp4;base64,YWJj')
        self.assertIn(b'<title>firefox-0@129-default-h264&lt;ip&gt;.h264</title>', page)
        self.assertIn(b'data:video/mp4;base64,YWJj', page)

    def test_chrome_skips_split_planes(self):
        with self.assertRaises(SystemExit) as result:
            main('chrome', '0@128', 'custom+GST_DEBUG=2+NVD_SPLIT_PLANES=1', 'h264-ip.h264', self.module)
        self.assertEqual(result.exception.code, 77)

    def test_chrome_flags(self):
        x11 = chrome_flags({'DISPLAY': ':0'})
        self.assertEqual(x11, ['--enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,'
                               'AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,'
                               'VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks'])
        env = {'DISPLAY': ':0', 'WAYLAND_DISPLAY': 'wayland-0'}
        flags = chrome_flags(env)
        self.assertIn('--ozone-platform=wayland', flags)
        self.assertIn('--use-angle=gl', flags)
        self.assertIn('--disable-features=Vulkan', flags)
        self.assertNotIn('--disable-gpu-sandbox', flags)
        env['NV_TEST_DISABLE_GPU_SANDBOX'] = '1'
        self.assertIn('--disable-gpu-sandbox', chrome_flags(env))

    def test_route(self):
        verify(self.success, '1', '129')
        verify(self.success, 'auto', '129')
        for gpu, node in [('0', '129'), ('1', '130')]:
            with self.assertRaises(RuntimeError):
                verify(self.success, gpu, node)

    def test_crash_after_submission(self):
        for message in [':FATAL:base/files/scoped_file.cc:45]', 'GPU process exited unexpectedly',
                        '[GFX1-]: Detect DeviceReset DeviceResetReason::RESET',
                        'CreateImageVAAPI(): failed to get VideoFrameSurface']:
            with self.assertRaises(RuntimeError):
                verify(self.success + '\n' + message, '1', '129')

    def test_fallback(self):
        with self.assertRaisesRegex(RuntimeError, 'possible software fallback'):
            verify(self.success, '1', '129', minimum_frames=12)
        verify(self.success * 2, '1', '129', minimum_frames=1)
        for output in ['', 'selected decode gpu_id 0x900 (minor 1)', self.success.replace('-> 0', '-> 1')]:
            with self.assertRaises(RuntimeError):
                verify(output, '1', '129')

    @patch.dict(os.environ, NVD_GPU='7', NVD_SPLIT_PLANES='1')
    def test_environment(self):
        env, _, _ = environment('auto@128', 'default', self.module)
        self.assertNotIn('NVD_GPU', env)
        self.assertNotIn('NVD_SPLIT_PLANES', env)
        env, _, _ = environment('1@129', 'split+NVD_SPLIT_PLANES=1+GST_DEBUG=2', self.module)
        self.assertEqual(env['NVD_GPU'], '1')
        self.assertEqual(env['NVD_SPLIT_PLANES'], '1')
        self.assertEqual(env['GST_DEBUG'], '2')
        self.assertEqual(env['LIBVA_DRIVERS_PATH'], '/build')

    def test_invalid_configuration(self):
        for route, variant in [('0', 'default'), ('0@129', 'bad+NVD_GPU=1'), ('1@128', 'bad+NVD_LOG=off')]:
            with self.assertRaises(ValueError):
                environment(route, variant, self.module)

    def test_profile_mapping(self):
        cases = [
            ({'codec_name': 'av1', 'profile': 'Main', 'pix_fmt': 'yuv420p10le'}, 32),
            ({'codec_name': 'vp8', 'profile': '0', 'pix_fmt': 'yuv420p'}, 14),
            ({'codec_name': 'vp9', 'profile': 'Profile 2', 'pix_fmt': 'yuv420p12le'}, 21),
            ({'codec_name': 'h264', 'profile': 'High 10', 'pix_fmt': 'yuv420p10le'}, 36),
            ({'codec_name': 'hevc', 'profile': 'Rext', 'pix_fmt': 'yuv422p10le'}, 24),
            ({'codec_name': 'hevc', 'profile': 'Main', 'pix_fmt': 'yuv420p'}, 17),
        ]
        for stream, expected in cases:
            self.assertEqual(va_profile(stream), expected)
        self.assertIsNone(va_profile({'codec_name': 'av1', 'profile': 'Experimental'}))

    @patch('playback.sample_profile', return_value=21)
    @patch('playback.driver_profiles', return_value={17, 19})
    def test_unsupported_profile(self, _profiles, _sample):
        self.assertEqual(unsupported_profile({}, '/dev/dri/renderD128', Path('vp9-inter-10bit.ivf')),
                         'VAProfileVP9Profile2')

    @patch('playback.sample_profile', return_value=19)
    @patch('playback.driver_profiles', return_value={17, 19})
    def test_supported_profile(self, _profiles, _sample):
        self.assertIsNone(unsupported_profile({}, '/dev/dri/renderD128', Path('vp9-inter.ivf')))

    @patch('playback.sample_profile', return_value=19)
    @patch('playback.driver_profiles', return_value=None)
    def test_unknown_driver_profiles(self, _profiles, _sample):
        self.assertIsNone(unsupported_profile({}, '/dev/dri/renderD128', Path('vp9-inter.ivf')))


if __name__ == '__main__':
    unittest.main()
