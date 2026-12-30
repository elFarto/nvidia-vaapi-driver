"""Exercise the batch launcher without a GPU, display or installed clients."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest


GPU1 = "GPU 1 0000:09:00.0 [10de:2f04] id=00000900 rm-instance=7 Test GPU"
GPU2 = "GPU 2 0000:04:00.0 [10de:2f04] id=00000400 rm-instance=3 Test GPU"


class TraceBatch(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        source = Path(__file__).resolve().parents[1] / "src/trace/trace-vdpau.py"
        self.script = self.root / "trace-nvdec"
        shutil.copyfile(source, self.script)
        (self.root / "rmtrace-cuvid.so").touch()
        self.program("rmtrace-info", f'echo "{GPU1}"\necho "report $@"')
        self.cuda = self.root / "cuda_devices.py"
        self.cuda.write_text('print("0 0000:09:00.0")')
        for name in ("ffmpeg", "mpv"):
            self.program(name, """
echo "$@"
echo "$LD_PRELOAD"
echo ioctl > "$RMTRACE_OUT"
case "$*" in
    *slow.ts*) exec sleep 10 ;;
    *error.ts*) exit 23 ;;
    *empty.ts*) exit 0 ;;
esac
instance=7
case "$*" in
    *"-hwaccel_device 1"*|*"--cuda-decode-device=1"*|*wrong.ts*) instance=3 ;;
esac
echo "submission=1 rm-instance=$instance" > "$RMTRACE_NVDEC"
case "$*" in
    *kepler*.ts*)
        echo "submission=1 rm-instance=$instance engine=MSVLD" > "$RMTRACE_NVDEC"
        echo "  picture setup va=0x1 bytes=256" >> "$RMTRACE_NVDEC"
        echo "submission=2 rm-instance=$instance engine=MSPDEC" >> "$RMTRACE_NVDEC"
        case "$*" in
            *unreadable*) echo "  picture setup va=0x2 bytes=0 unavailable" ;;
            *) echo "  picture setup va=0x2 bytes=256" ;;
        esac >> "$RMTRACE_NVDEC"
        case "$*" in
            *partial*) ;;
            *) echo "submission=3 rm-instance=$instance engine=MSPPP" >> "$RMTRACE_NVDEC" ;;
        esac
        exit 0 ;;
    *mixed.ts*) echo "submission=2 rm-instance=3" >> "$RMTRACE_NVDEC" ;;
    *unknown.ts*) echo "submission=1" > "$RMTRACE_NVDEC" ;;
esac
printf '\\n  picture setup va=0x1 bytes=0 unavailable\\n  picture setup va=0x2 bytes=64 requested=64\\n' >> "$RMTRACE_NVDEC"
""")
        self.archive = self.root / "result.tar.gz"

    def program(self, name, body):
        path = self.root / name
        path.write_text("#!/bin/sh\n" + body + "\n")
        path.chmod(0o700)

    def launch(self, *args):
        env = dict(os.environ, PATH=f"{self.root}:{os.environ['PATH']}")
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "VDPAU_DRIVER"):
            env.pop(key, None)
        return subprocess.run([sys.executable, self.script, "-o", self.archive, *args],
                              env=env,
                              cwd=self.root, capture_output=True, text=True, timeout=6)

    def test_kepler_capture(self):
        names = ("kepler.ts", "kepler-partial.ts", "kepler-unreadable.ts")
        for name in names:
            (self.root / name).touch()
        result = self.launch("--info-only", *names)
        self.assertEqual(result.returncode, 1, result.stderr)
        with tarfile.open(self.archive) as archive:
            summary = archive.extractfile("capture.txt").read().decode()
            self.assertIn("PASS 'kepler.ts'", summary)
            self.assertIn("MSVLD=1 MSPDEC=1 MSPPP=1 MSVLD_setups=1 MSPDEC_setups=1", summary)
            self.assertIn("INCOMPLETE 'kepler-partial.ts'", summary)
            self.assertIn("INCOMPLETE 'kepler-unreadable.ts'", summary)
            self.assertIn("MSPPP=0", summary)
            self.assertIn("MSPDEC_setups=0", summary)

    def test_partial_archive(self):
        for name in ("error.ts", "slow.ts", "empty.ts", "working video.ivf", "reference.nv12"):
            (self.root / name).touch()
        result = self.launch("--samples", ".", "--timeout", "1")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(self.archive.stat().st_mode & 0o777, 0o600)
        with tarfile.open(self.archive) as archive:
            summary = archive.extractfile("capture.txt").read().decode()
            self.assertIn("captures=4 passed=1 incomplete=3", summary)
            self.assertIn("exit=124", summary)
            self.assertIn("exit=23", summary)
            self.assertIn("004 PASS 'working video.ivf' exit=0 pushbuffers=1 picture_setups=1", summary)
            self.assertEqual(archive.extractfile("report.txt").read(), f"{GPU1}\nreport \n".encode())
            self.assertIn(b"+cuda", archive.extractfile("004/client.log").read())
            self.assertNotIn("reference.nv12", summary)

    def test_default_manifest(self):
        fixtures = self.root / "tests/fixtures"
        fixtures.mkdir(parents=True)
        (fixtures / "compat.txt").write_text("vp9-inter.ivf\nh264-ip.h264\n")
        (fixtures / "unrelated.ivf").touch()
        (fixtures / "vp9-inter.ivf").touch()
        self.assertNotEqual(self.launch().returncode, 0)
        self.assertFalse(self.archive.exists())
        (fixtures / "h264-ip.h264").touch()
        result = self.launch()
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.archive) as archive:
            summary = archive.extractfile("capture.txt").read().decode()
            self.assertIn("captures=2 passed=2", summary)
            self.assertIn("001 PASS 'vp9-inter.ivf'", summary)
            self.assertEqual(summary.count("sha256="), 2)
            self.assertNotIn("unrelated", summary)

    def test_render_node_denied_keeps_nvdec_capture(self):
        self.program("rmtrace-info", f'echo "{GPU1}"\necho "inventory ready"')
        (self.root / "av1.ivf").touch()
        result = self.launch("--samples", ".")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.archive) as archive:
            self.assertIn(b"inventory ready", archive.extractfile("report.txt").read())
            self.assertIn(b"captures=1 passed=1 incomplete=0", archive.extractfile("capture.txt").read())
            self.assertIn(b"picture setup", archive.extractfile("001/nvdec.log").read())

    def test_headless_clients_without_vdpau(self):
        for name in ("mpeg1-ipb.ts", "vp8.ivf", "av1.ivf", "mpeg2.ts", "a.hevc"):
            (self.root / name).touch()
        for client in ("ffmpeg", "mpv"):
            with self.subTest(client=client):
                result = self.launch("--samples", ".", "--client", client)
                self.assertEqual(result.returncode, 0, result.stderr)
                with tarfile.open(self.archive) as archive:
                    summary = archive.extractfile("capture.txt").read().decode()
                    self.assertIn("captures=4 passed=4 incomplete=0", summary)
                    self.assertNotIn("mpeg1-ipb.ts", summary)
                    self.assertIn("backend=nvdec", summary)
                    for index in range(1, 5):
                        log = archive.extractfile(f"{index:03}/client.log").read()
                        self.assertIn(b"rmtrace-cuvid.so", log)
                        if client == "ffmpeg":
                            self.assertIn(b"-hwaccel cuda -hwaccel_output_format cuda", log)
                            self.assertIn(b"-pix_fmt +cuda -f null", log)
                        else:
                            self.assertIn(b"--vo=null --hwdec=nvdec-copy", log)
                            self.assertIn(b"--hwdec-software-fallback=no", log)
                self.archive.unlink()

    def test_optional_vdpau(self):
        (self.root / "a.ts").touch()
        result = self.launch("--backend", "vdpau", "a.ts")
        self.assertIn("missing rmtrace.so", result.stderr)
        self.assertFalse(self.archive.exists())
        (self.root / "rmtrace.so").touch()
        result = self.launch("--backend", "vdpau", "a.ts")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.archive) as archive:
            log = archive.extractfile("001/client.log").read()
            self.assertIn(b"rmtrace.so", log)
            self.assertIn(b"+vdpau", log)

    def test_failed_report_keeps_results_and_captures(self):
        (self.root / "a.ts").touch()
        self.program("rmtrace-info", f'echo "{GPU1}"\necho "$@"\necho "inventory FAIL" >&2\nexit 1')
        result = self.launch("--minor", "1", "--test-timeout", "7", "a.ts")
        self.assertEqual(result.returncode, 1, result.stderr)
        with tarfile.open(self.archive) as archive:
            self.assertEqual(archive.extractfile("report.txt").read(),
                             f"{GPU1}\n--minor 1\ninventory FAIL\n".encode())
            summary = archive.extractfile("capture.txt").read()
            self.assertIn(b"report_exit=1", summary)
            self.assertIn(b"captures=1 passed=1 incomplete=0", summary)
            self.assertIn(b"submission=1", archive.extractfile("001/nvdec.log").read())

    def test_reordered_devices_and_minor_filter(self):
        self.program("rmtrace-info", f'echo "{GPU2}"\necho "{GPU1}"')
        self.cuda.write_text('print("0 0000:09:00.0")\nprint("1 0000:04:00.0")')
        (self.root / "a.ts").touch()
        for client in ("ffmpeg", "mpv"):
            for extra in ([], ["--minor", "2"]):
                with self.subTest(client=client, extra=extra):
                    result = self.launch("--client", client, *extra, "a.ts")
                    self.assertEqual(result.returncode, 0, result.stdout)
                    with tarfile.open(self.archive) as archive:
                        summary = archive.extractfile("capture.txt").read().decode()
                        self.assertIn("minor=2 pci=0000:04:00.0 rm-instance=3 cuda=1 gpu-verified=1", summary)
                        self.assertEqual("minor=1 pci=0000:09:00.0 rm-instance=7 cuda=0" in summary, not extra)
                        self.assertIn("targets=1/1" if extra else "targets=2/2", summary)
                    self.archive.unlink()

    def test_wrong_unknown_and_mixed_submission_devices(self):
        for name in ("wrong.ts", "unknown.ts", "mixed.ts"):
            (self.root / name).touch()
        result = self.launch("--samples", ".")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout.count("gpu-verified=0"), 3)
        self.archive.unlink()
        (self.root / "rmtrace.so").touch()
        result = self.launch("--backend", "vdpau", "--minor", "1", "wrong.ts")
        self.assertEqual(result.returncode, 1)
        self.assertIn("observed-rm=3", result.stdout)

    def test_hidden_or_ambiguous_device(self):
        self.program("rmtrace-info", f'echo "{GPU2}"\necho "{GPU1}"')
        (self.root / "a.ts").touch()
        result = self.launch("a.ts")
        self.assertEqual(result.returncode, 1)
        self.assertIn("CUDA matches=0", result.stdout)
        self.assertIn("gpu-verified=1", result.stdout)
        self.archive.unlink()
        self.cuda.write_text('print("0 0000:09:00.0")\nprint("1 0000:09:00.0")')
        result = self.launch("--minor", "1", "a.ts")
        self.assertEqual(result.returncode, 1)
        self.assertIn("CUDA matches=2", result.stdout)
        with tarfile.open(self.archive) as archive:
            self.assertNotIn("001/client.log", archive.getnames())
            self.assertIn("cuda-devices.txt", archive.getnames())

    def test_report_modes(self):
        (self.root / "a.ts").touch()
        for flag in ("--info-only", "--full-report"):
            with self.subTest(flag=flag):
                result = self.launch(flag, "a.ts")
                self.assertEqual(result.returncode, 0, result.stderr)
                with tarfile.open(self.archive) as archive:
                    report = archive.extractfile("report.txt").read()
                    self.assertEqual(report, f"{GPU1}\nreport \n".encode())
                self.archive.unlink()

    def test_explicit_mpv_and_exclusive_output(self):
        (self.root / "a.ts").touch()
        result = self.launch("--client", "mpv", "--frames", "3", "a.ts", "a.ts")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.archive) as archive:
            for index in ("001", "002"):
                log = archive.extractfile(f"{index}/client.log").read()
                self.assertIn(b"--frames=3", log)
                self.assertIn(b"--hwdec=nvdec-copy", log)
        before = self.archive.read_bytes()
        self.assertNotEqual(self.launch("a.ts").returncode, 0)
        self.assertEqual(before, self.archive.read_bytes())


if __name__ == "__main__":
    unittest.main()
