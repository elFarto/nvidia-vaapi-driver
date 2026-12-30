#!/usr/bin/env python3
"""Bundle GPU inventory and headless NVDEC captures in one archive."""
import argparse
import hashlib
import uuid
from dataclasses import dataclass
import os
from pathlib import Path
import re
import resource
import shutil
import subprocess
import sys
import tarfile
import tempfile


VIDEO_SUFFIXES = {".ts", ".ivf", ".m4v", ".h264", ".hevc", ".vc1", ".mkv", ".mp4", ".webm"}
SETUP = re.compile(rb"\s*picture setup va=\S+ bytes=[1-9]")


def positive(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


@dataclass(frozen=True)
class GPU:
    minor: int
    pci: str
    instance: int

    def label(self):
        return f"minor={self.minor} pci={self.pci} rm-instance={self.instance}"


def inventory(report, minor):
    # Only accept complete device records from rmtrace-info.
    matches = re.findall(r"^GPU (\d+) ([0-9a-f]+:[0-9a-f]{2}:[0-9a-f]{2}\.\d) "
                         r"\[[0-9a-f]+:[0-9a-f]+\] id=[0-9a-f]+ rm-instance=(\d+) ", report, re.M)
    return [GPU(int(number), pci, int(instance)) for number, pci, instance in matches
            if minor is None or int(number) == minor]


def targets(args, gpus, tracer, root, summary):
    if not gpus:
        summary.append("INCOMPLETE no matching GPU in report")
        return []
    if args.backend == "vdpau":
        # DISPLAY selects a single GPU. Identify it from the observed submissions.
        return [(gpus, None)]

    # Probe in a separate process with the same CUDA visibility and ordering
    # as the clients. The Linux device minor is not a CUDA ordinal.
    log = root / "cuda-devices.txt"
    status = run([sys.executable, tracer.parent / "cuda_devices.py"], log, args.timeout)
    if status:
        summary.append(f"INCOMPLETE CUDA discovery exit={status}, see cuda-devices.txt")
        return []
    devices = re.findall(r"^(\d+) (\S+)$", log.read_text(errors="replace"), re.M)
    selected = []
    for gpu in gpus:
        ordinals = [int(index) for index, pci in devices if pci == gpu.pci]
        if len(ordinals) != 1 or sum(g.instance == gpu.instance for g in gpus) != 1:
            summary.append(f"INCOMPLETE {gpu.label()} missing or ambiguous GPU mapping "
                           f"(CUDA matches={len(ordinals)})")
            continue
        selected.append(([gpu], ordinals[0]))
    return selected


def client_command(client, frames, video, backend, ordinal):
    if client == "mpv":
        # nvdec-copy works with the null video output, without a graphics context.
        if backend == "nvdec":
            output = ["--vo=null", "--hwdec=nvdec-copy", f"--cuda-decode-device={ordinal}"]
        else:
            output = ["--vo=vdpau", "--hwdec=vdpau"]
        return ["mpv", "--no-config", "-v", "--no-ytdl", "--no-audio", "--no-sub",
                *output, "--hwdec-codecs=all",
                "--hwdec-software-fallback=no", "--untimed", f"--frames={frames}",
                "--", video]
    # FFmpeg calls the NVDEC hardware device and pixel format "cuda".
    fmt = "cuda" if backend == "nvdec" else "vdpau"
    device = ["-hwaccel_device", str(ordinal)] if backend == "nvdec" else []
    return ["ffmpeg", "-nostdin", "-loglevel", "verbose", "-xerror", "-abort_on",
            "empty_output", "-hwaccel", fmt, "-hwaccel_output_format", fmt, *device,
            "-i", video, "-map", "0:v:0", "-an", "-sn", "-dn", "-frames:v", str(frames),
            "-c:v", "wrapped_avframe", "-pix_fmt", f"+{fmt}", "-f", "null", "-"]


def run(command, log, timeout, env=None):
    with log.open("wb") as output:
        try:
            process = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=output,
                                     stderr=subprocess.STDOUT, timeout=timeout, env=env)
            return process.returncode
        except subprocess.TimeoutExpired:
            output.write(f"\nTimed out after {timeout} seconds\n".encode())
            return 124
        except OSError as error:
            output.write(f"Cannot launch client: {error}\n".encode())
            return 127


def capture(args, tracer, video, directory, candidates, ordinal):
    directory.mkdir()
    rm = directory / "rmtrace.log"
    nvdec = directory / "nvdec.log"
    rm.touch()
    nvdec.touch()
    env = dict(os.environ, LD_PRELOAD=str(tracer),
               RMTRACE_OUT=str(rm), RMTRACE_NVDEC=str(nvdec))
    if args.backend == "vdpau":
        env["VDPAU_DRIVER"] = "nvidia"
    command = client_command(args.client, args.frames, video, args.backend, ordinal)
    status = run(command, directory / "client.log", args.timeout, env)
    submissions = pictures = 0
    engines = dict.fromkeys(("MSVLD", "MSPDEC", "MSPPP"), 0)
    setups = dict.fromkeys(("MSVLD", "MSPDEC"), 0)
    engine = None
    observed = set()
    with nvdec.open("rb") as log:
        for line in log:
            if line.startswith(b"submission="):
                submissions += 1
                match = re.search(rb" engine=(MSVLD|MSPDEC|MSPPP)\b", line)
                engine = match[1].decode() if match else None
                if engine:
                    engines[engine] += 1
                match = re.search(rb" rm-instance=(\d+)\b", line)
                instance = int(match[1]) if match else 0xffffffff
                observed.add(instance if instance != 0xffffffff else -1)
            elif SETUP.match(line):
                pictures += 1
                if engine in setups:
                    setups[engine] += 1
    rm_bytes = rm.stat().st_size
    # A successful client exit alone can also mean software decoding.
    matches = [gpu for gpu in candidates if observed == {gpu.instance}]
    verified = len(matches) == 1
    identity = matches[0].label() if verified else (
        candidates[0].label() if len(candidates) == 1 else "minor=unknown")
    if ordinal is not None:
        identity += f" cuda={ordinal}"
    if not verified:
        instances = [str(i) if i >= 0 else "unknown" for i in sorted(observed)]
        identity += " observed-rm=" + (",".join(instances) or "none")
    ok = verified and status == 0 and rm_bytes > 0 and submissions > 0 and pictures > 0
    if any(engines.values()):
        ok = ok and all(engines.values()) and all(setups.values())
        identity += "".join(f" {name}={count}" for name, count in engines.items())
        identity += "".join(f" {name}_setups={count}" for name, count in setups.items())
    line = (f"{directory.name} {'PASS' if ok else 'INCOMPLETE'} {video.name!r} "
            f"exit={status} pushbuffers={submissions} picture_setups={pictures} backend={args.backend} {identity} gpu-verified={int(verified)}")
    (directory / "capture.txt").write_text(
        f"{line}\nrm_log_bytes={rm_bytes} nvdec_log_bytes={nvdec.stat().st_size}\n")
    return ok, line


def collect(args, videos, tracer, stream):
    with tempfile.TemporaryDirectory(prefix="nvdec-trace-") as temp:
        root = Path(temp).resolve()
        report = root / "report.txt"
        command = [tracer.parent / "rmtrace-info"]
        if args.minor is not None:
            command.extend(["--minor", str(args.minor)])
        report_status = run(command, report, args.report_timeout)
        report_text = report.read_text(errors="replace")
        print(report_text, end="", flush=True)
        summary = [f"client={args.client} backend={args.backend} max_frames={args.frames} "
                   f"timeout_seconds={args.timeout} "
                   f"report_timeout_seconds={args.report_timeout} report_exit={report_status}"]
        gpus = inventory(report_text, args.minor)
        selected = targets(args, gpus, tracer, root, summary)
        for warning in summary[1:]:
            print(warning, flush=True)
        for video in videos:
            digest = hashlib.sha256()
            with video.open("rb") as src:
                for block in iter(lambda: src.read(1024 * 1024), b""):
                    digest.update(block)
            summary.append(f"sha256={digest.hexdigest()} file={video.name!r}")
        expected = len(gpus) if args.backend == "nvdec" else 1
        passed = count = 0
        with tarfile.open(fileobj=stream, mode="w:gz") as archive:
            archive.add(report, "report.txt")
            if (root / "cuda-devices.txt").exists():
                archive.add(root / "cuda-devices.txt", "cuda-devices.txt")
            for candidates, ordinal in selected:
                for video in videos:
                    count += 1
                    directory = root / f"{count:03}"
                    ok, line = capture(args, tracer, video, directory, candidates, ordinal)
                    print(line, flush=True)
                    summary.append(line)
                    passed += ok
                    archive.add(directory, directory.name)
                    shutil.rmtree(directory)
            summary.append(f"captures={count} passed={passed} incomplete={count - passed} "
                           f"targets={len(selected)}/{expected}")
            (root / "capture.txt").write_text("\n".join(summary) + "\n")
            archive.add(root / "capture.txt", "capture.txt")
        ok = report_status == 0 and count > 0 and passed == count and len(selected) == expected
        return ok, passed, count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("-o", "--output", type=Path, help="new .tar.gz archive")
    destination.add_argument("--auto-output", action="store_true", help="create a unique archive in the build directory")
    parser.add_argument("--backend", choices=("nvdec", "vdpau"), default="nvdec",
                        help="headless NVDEC (default) or optional X11 VDPAU")
    parser.add_argument("--client", choices=("ffmpeg", "mpv"), default="ffmpeg")
    parser.add_argument("--frames", type=positive, default=16, help="output frames per video (16)")
    parser.add_argument("--timeout", type=positive, default=60, help="seconds per trace client (60)")
    parser.add_argument("--test-timeout", type=positive, default=30,
                        help="ignored; retained for compatibility with older scripts")
    parser.add_argument("--report-timeout", type=positive, default=1200,
                        help="seconds for the GPU inventory command (1200)")
    parser.add_argument("--minor", type=int, help="select /dev/nvidiaN for the report and trace")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--info-only", action="store_true",
                      help="ignored; retained for compatibility with older scripts")
    mode.add_argument("--full-report", action="store_true",
                      help="ignored; retained for compatibility with older scripts")
    parser.add_argument("--samples", type=Path, help="scan a custom fixture directory")
    parser.add_argument("videos", type=Path, nargs="*", help="local files, default compatibility manifest")
    args = parser.parse_args()
    if args.test_timeout > 86400:
        parser.error("--test-timeout must be at most 86400 seconds")
    build = Path(__file__).resolve().parent
    tracer = build / ("rmtrace-cuvid.so" if args.backend == "nvdec" else "rmtrace.so")
    if not tracer.is_file():
        parser.error(f"missing {tracer.name}, rebuild with meson compile -C build"
                     + (" with VDPAU and X11 headers installed" if args.backend == "vdpau" else ""))
    if args.minor is not None and not 0 <= args.minor <= 0xffffffff:
        parser.error("invalid GPU minor")
    if not shutil.which(args.client):
        parser.error(f"{args.client} is not in PATH")
    if args.auto_output:
        args.output = build / f"compat-{uuid.uuid4().hex}.tar.gz"
        if args.minor is None and "NV_TRACE_MINOR" in os.environ:
            try:
                args.minor = int(os.environ["NV_TRACE_MINOR"])
            except ValueError:
                parser.error("NV_TRACE_MINOR must be a decimal NVIDIA minor")
            if not 0 <= args.minor <= 0xffffffff:
                parser.error("invalid NV_TRACE_MINOR")
        print(f"Capture archive: {args.output}", flush=True)
    videos = args.videos
    if not videos and args.samples is not None:
        if not args.samples.is_dir():
            parser.error(f"not a sample directory: {args.samples}")
        videos = sorted(p for p in args.samples.iterdir()
                        if p.is_file() and p.suffix.lower() in VIDEO_SUFFIXES and p.name != "mpeg1-ipb.ts")
    elif not videos:
        directory = build / "tests/fixtures"
        manifest = directory / "compat.txt"
        if not manifest.is_file():
            parser.error("missing compatibility manifest, reconfigure the build or supply video files")
        videos = [directory / name for name in manifest.read_text().splitlines()]
    if not videos:
        parser.error("no videos found, provide files or run meson compile -C build compat-samples")
    for video in videos:
        if not video.is_file():
            parser.error(f"not a local video file: {video} (use the trace-compat target for automatic generation)")
    videos = [video.absolute() for video in videos]
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    os.umask(0o077)
    with args.output.open("xb") as stream:
        try:
            ok, passed, count = collect(args, videos, tracer, stream)
        except BaseException:
            args.output.unlink()
            raise
    print(f"Trace batch {'PASS' if ok else 'INCOMPLETE'} ({passed}/{count} captured) {args.output}")
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except OSError as error:
        sys.exit(f"{Path(sys.argv[0]).name}: {error}")
