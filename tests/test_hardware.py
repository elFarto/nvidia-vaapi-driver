"""Check the fixture catalogue and failure reporting without a GPU."""
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from fixtures.media import clips, HEADERS, PIXELS, reference, vc1_source
import hardware


class Media(unittest.TestCase):
    def test_catalog(self):
        compat = [name for name, clip in clips.items() if clip.compat]
        self.assertEqual([name.split('-')[0] for name in compat],
                         ['mpeg2', 'mpeg4', 'vc1', 'h264', 'hevc', 'vp8', 'vp9', 'av1'])
        self.assertEqual(sum(clips[name].frames for name in compat), 148)
        for clip in clips.values():
            self.assertIn(clip.fmt, PIXELS)
            self.assertGreater(clip.frames, 0)
            self.assertRegex(clip.size, r'^[1-9]\d*x[1-9]\d*$')
        for name in HEADERS:
            self.assertIn(name + '.ivf', clips)

    def test_invalid_cache(self):
        with TemporaryDirectory() as tmp:
            source = Path(tmp) / 'SA00050.vc1'
            source.write_bytes(b'corrupt')
            with patch.dict(os.environ, VC1_FATE_SAMPLE=str(source)):
                with self.assertRaisesRegex(ValueError, 'Invalid VC-1'):
                    vc1_source(Path(tmp))

    @patch('fixtures.media.subprocess.run')
    def test_short_reference(self, _ffmpeg):
        with TemporaryDirectory() as tmp:
            output = Path(tmp) / 'short.p010'
            output.touch()
            with self.assertRaisesRegex(ValueError, 'reference length'):
                reference(Path('vp9-inter-10bit.ivf'), output, False)

    @patch('hardware.driver_profiles', return_value=None)
    def test_probe_failure(self, _profiles):
        with self.assertRaisesRegex(RuntimeError, 'query VA profiles'):
            hardware.check_profile({}, 'device', 'clip')

    @patch('hardware.driver_profiles', return_value={19})
    @patch('hardware.sample_profile', return_value=21)
    def test_unsupported_profile(self, _sample, _profiles):
        with self.assertRaises(SystemExit) as error:
            hardware.check_profile({}, 'device', 'clip')
        self.assertEqual(error.exception.code, 77)

    @patch('hardware.check_profile')
    @patch('hardware.subprocess.run')
    def test_require_evidence(self, ffmpeg, _profiles):
        with TemporaryDirectory() as tmp:
            src = Path(tmp) / 'vp9-intra-only-reference-384x216.ivf'
            src.touch()
            log = 'vaEndPicture context 0x1 -> 0 (decode 0, DRM 128)\n'
            ffmpeg.return_value.stdout = log
            for mode, reason in [('egl', 'EGL comparison'), ('pending', 'Pending writer'),
                                 ('import-export', 'surface import')]:
                with self.subTest(mode=mode), self.assertRaisesRegex(RuntimeError, reason):
                    hardware.run('0@128', 'driver.so', mode, src, 'reference')
            ffmpeg.return_value.stdout += 'retiring foreign writer 2\nMatched 2 NV12 frames\n'
            hardware.run('0@128', 'driver.so', 'pending', src, 'reference')


if __name__ == '__main__':
    unittest.main()
