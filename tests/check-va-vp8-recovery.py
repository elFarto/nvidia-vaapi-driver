"""Check VP8 error concealment and keyframe recovery on expected VA output."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess

WIDTH, HEIGHT = 398, 258
FRAME_BYTES = WIDTH * HEIGHT * 3 // 2
FRAMES = 24
GOP = 8
DAMAGED_FRAME = 4
RECOVERY_FRAME = 8


class RangeDecoder:
    """Minimal VP8 boolean decoder for the compressed frame header."""

    def __init__(self, data):
        if len(data) < 1:
            raise ValueError("empty VP8 first partition")
        self.data = data
        self.pos = 3
        self.high = 255
        self.bits = -16
        self.code = int.from_bytes(data[0:3], "big")

    def _renorm(self):
        shift = 8 if self.high == 0 else 8 - self.high.bit_length()
        self.high = (self.high << shift) & 0xFF
        self.code = (self.code << shift) & 0xFFFFFFFF
        self.bits += shift
        if self.bits >= 0 and self.pos < len(self.data):
            pair = self.data[self.pos:self.pos + 2]
            if len(pair) < 2:
                pair = pair + b"\0"
            self.code |= int.from_bytes(pair, "big") << self.bits
            self.code &= 0xFFFFFFFF
            self.pos += 2
            self.bits -= 16

    def bit(self, prob=128):
        self._renorm()
        low = 1 + (((self.high - 1) * prob) >> 8)
        low_shift = low << 16
        value = self.code >= low_shift
        if value:
            self.high -= low
            self.code -= low_shift
        else:
            self.high = low
        return int(value)

    def uint(self, bits):
        value = 0
        for _ in range(bits):
            value = (value << 1) | self.bit()
        return value

    def sint(self, bits):
        if not self.bit():
            return 0
        value = self.uint(bits)
        return -value if self.bit() else value


def parse_frame(payload):
    if len(payload) < 3:
        raise ValueError("truncated VP8 frame tag")
    tag = int.from_bytes(payload[:3], "little")
    key = not (tag & 1)
    profile = (tag >> 1) & 7
    first = tag >> 5
    offset = 3
    width = height = None
    if key:
        if payload[3:6] != b"\x9d\x01\x2a":
            raise ValueError("invalid VP8 keyframe start code")
        width = int.from_bytes(payload[6:8], "little") & 0x3FFF
        height = int.from_bytes(payload[8:10], "little") & 0x3FFF
        offset = 10
    if offset + first > len(payload):
        raise ValueError("VP8 first partition exceeds packet")
    header = payload[offset:offset + first]
    decoder = RangeDecoder(header)
    if key:
        decoder.bit()
        decoder.bit()
    if decoder.bit():
        update_map = decoder.bit()
        update_data = decoder.bit()
        if update_data:
            decoder.bit()
            for _ in range(4):
                decoder.sint(7)
            for _ in range(4):
                decoder.sint(6)
        if update_map:
            for _ in range(3):
                if decoder.bit():
                    decoder.uint(8)
    decoder.bit()  # loop filter type
    decoder.uint(6)  # loop filter level
    decoder.uint(3)  # sharpness
    if decoder.bit():
        if decoder.bit():
            for _ in range(4):
                if decoder.bit():
                    decoder.uint(6)
                    decoder.bit()
            for _ in range(4):
                if decoder.bit():
                    decoder.uint(6)
                    decoder.bit()
    log2_partitions = decoder.uint(2)
    table = offset + first
    count = 1 << log2_partitions
    table_end = table + 3 * (count - 1)
    if table_end > len(payload):
        raise ValueError("VP8 token partition table exceeds packet")
    sizes = [int.from_bytes(payload[table + 3 * i:table + 3 * i + 3], "little") for i in range(count - 1)]
    remaining = len(payload) - table_end - sum(sizes)
    if remaining <= 0 or any(size <= 0 for size in sizes):
        raise ValueError("invalid VP8 token partition sizes")
    offsets = []
    cursor = table_end
    for size in sizes + [remaining]:
        offsets.append((cursor, cursor + size))
        cursor += size
    if cursor != len(payload):
        raise ValueError("VP8 partitions do not cover the packet")
    return {
        "key": key,
        "profile": profile,
        "width": width,
        "height": height,
        "partitions": count,
        "token_offsets": offsets,
    }


def read_ivf(path):
    data = path.read_bytes()
    if len(data) < 32 or data[:4] != b"DKIF":
        raise ValueError(f"{path}: not an IVF file")
    header = data[:32]
    count = struct.unpack_from("<I", header, 24)[0]
    packets = []
    offset = 32
    while offset < len(data):
        if offset + 12 > len(data):
            raise ValueError(f"{path}: truncated IVF packet header")
        size, timestamp = struct.unpack_from("<IQ", data, offset)
        payload = data[offset + 12:offset + 12 + size]
        if len(payload) != size:
            raise ValueError(f"{path}: truncated IVF packet")
        packets.append((timestamp, payload))
        offset += 12 + size
    if offset != len(data) or len(packets) != count:
        raise ValueError(f"{path}: unexpected IVF frame count")
    return header, packets


def write_ivf(path, header, packets):
    output = bytearray(header[:32])
    struct.pack_into("<I", output, 24, len(packets))
    for timestamp, payload in packets:
        output += struct.pack("<IQ", len(payload), timestamp)
        output += payload
    path.write_bytes(output)


def encode(path):
    subprocess.run([
        "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-y",
        "-f", "lavfi", "-i", f"testsrc2=size={WIDTH}x{HEIGHT}:rate=30",
        "-frames:v", str(FRAMES), "-an", "-c:v", "libvpx", "-pix_fmt", "yuv420p",
        "-crf", "25", "-b:v", "2M", "-g", str(GOP), "-auto-alt-ref", "0",
        "-lag-in-frames", "0", "-slices", "4",
        "-error-resilient", "default+partitions", "-f", "ivf", str(path),
    ], check=True)


def make_reference(input_path, output_path):
    subprocess.run([
        "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-y",
        "-c:v", "libvpx", "-i", str(input_path), "-map", "0:v:0",
        "-pix_fmt", "nv12", "-fps_mode", "passthrough", "-f", "rawvideo",
        str(output_path),
    ], check=True)
    reference = output_path.read_bytes()
    if len(reference) != FRAMES * FRAME_BYTES:
        raise ValueError("unexpected VP8 reference frame count")
    return reference


def generate_variants(out, header, packets, reference):
    control = []
    keyframes = [i for i, (_, payload) in enumerate(packets) if parse_frame(payload)["key"]]
    if keyframes != [0, 8, 16]:
        raise ValueError(f"unexpected VP8 key frames: {keyframes}")
    for index, (_, payload) in enumerate(packets):
        frame = parse_frame(payload)
        if frame["profile"] != 0 or frame["partitions"] != 4:
            raise ValueError(f"frame {index}: expected VP8 version 0 with four token partitions")
        if frame["key"] and (frame["width"], frame["height"]) != (WIDTH, HEIGHT):
            raise ValueError(f"frame {index}: unexpected keyframe dimensions")
    frame = parse_frame(packets[DAMAGED_FRAME][1])
    partitions = frame["token_offsets"]
    if len(partitions) != 4:
        raise ValueError("expected four token partitions on damaged frame")

    write_ivf(out / "control.ivf", header, packets)
    (out / "control.nv12").write_bytes(reference)
    cases = [("control", "control.nv12", FRAMES, None, None)]

    for dropped in (4, 7):
        shifted = [packet for i, packet in enumerate(packets) if i != dropped]
        name = f"drop-frame-{dropped}"
        write_ivf(out / f"{name}.ivf", header, shifted)
        dropped_reference = reference[:dropped * FRAME_BYTES] + reference[(dropped + 1) * FRAME_BYTES:]
        reference_path = out / f"{name}.nv12"
        reference_path.write_bytes(dropped_reference)
        if dropped == 4:
            cases.append((name, reference_path.name, FRAMES - 1, dropped, RECOVERY_FRAME - 1))
        else:
            cases.append((name, reference_path.name, FRAMES - 1, None, None))

    def replace_frame(index, payload):
        changed = list(packets)
        timestamp = changed[index][0]
        changed[index] = (timestamp, bytes(payload))
        return changed

    payload = bytearray(packets[DAMAGED_FRAME][1])
    last_start, last_end = partitions[-1]
    # The final partition has an implicit length. Remove all its bytes
    # while retaining the frame timestamp and the three explicit sizes.
    write_ivf(out / "drop-last-partition.ivf", header,
              replace_frame(DAMAGED_FRAME, payload[:last_start]))
    cases.append(("drop-last-partition", "drop-frame-4.nv12", FRAMES - 1, DAMAGED_FRAME, RECOVERY_FRAME - 1))

    payload[last_start:last_end] = bytes(last_end - last_start)
    write_ivf(out / "zero-last-partition.ivf", header, replace_frame(DAMAGED_FRAME, payload))
    cases.append(("zero-last-partition", "control.nv12", FRAMES, DAMAGED_FRAME, RECOVERY_FRAME))

    payload = bytearray(packets[DAMAGED_FRAME][1])
    del payload[last_start + (last_end - last_start) // 2:]
    write_ivf(out / "truncate-last-partition.ivf", header, replace_frame(DAMAGED_FRAME, payload))
    cases.append(("truncate-last-partition", "control.nv12", FRAMES, DAMAGED_FRAME, RECOVERY_FRAME))

    payload = bytearray(packets[DAMAGED_FRAME][1])
    first_start, first_end = partitions[0]
    payload[first_start:first_end] = bytes(first_end - first_start)
    write_ivf(out / "zero-first-partition.ivf", header, replace_frame(DAMAGED_FRAME, payload))
    cases.append(("zero-first-partition", "control.nv12", FRAMES, DAMAGED_FRAME, RECOVERY_FRAME))
    return cases


def decode(name, out, env, node, frames):
    process = subprocess.run([
        "ffmpeg", "-nostdin", "-v", "error", "-filter_threads", "1",
        "-init_hw_device", f"drm=out:{node}", "-filter_hw_device", "out",
        "-hwaccel", "vaapi", "-hwaccel_device", node,
        "-hwaccel_output_format", "vaapi", "-i", str(out / f"{name}.ivf"),
        "-map", "0:v:0", "-vf", "hwmap=mode=read,format=drm_prime",
        "-fps_mode", "passthrough", "-f", "null", "-",
    ], capture_output=True, text=True, env=env, timeout=60)
    (out / f"{name}.log").write_text(process.stderr)
    if process.returncode:
        raise RuntimeError(f"{name}: ffmpeg failed; see {out}/{name}.log")
    results = []
    for line in process.stderr.splitlines():
        match = re.fullmatch(r"FRAME (\d+) (MATCH|MISMATCH) peak=(\d+) mismatches=(\d+)", line)
        if match:
            index = int(match[1])
            if index != len(results):
                raise RuntimeError(f"{name}: unexpected frame sequence; see {out}/{name}.log")
            results.append(match[2] == "MATCH")
    if len(results) != frames:
        raise RuntimeError(f"{name}: expected {frames} outputs, got {len(results)}; see {out}/{name}.log")
    expected_summary = f"Checked {frames} NV12 frames, {results.count(False)} mismatched"
    if expected_summary not in process.stderr:
        raise RuntimeError(f"{name}: missing '{expected_summary}'; see {out}/{name}.log")
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("build", "node", "out"):
        parser.add_argument(arg)
    args = parser.parse_args()
    build = Path(args.build).resolve()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    encode(out / "resilient.ivf")
    header, packets = read_ivf(out / "resilient.ivf")
    reference = make_reference(out / "resilient.ivf", out / "reference.nv12")
    cases = generate_variants(out, header, packets, reference)

    env = dict(os.environ,
               LIBVA_DRIVER_NAME="nvidia", LIBVA_DRIVERS_PATH=str(build),
               NV_TEST_DRM=args.node, NV_TEST_REPORT_MISMATCHES="1",
               LD_PRELOAD=str(build / "libva-mpeg2-egl.so"))
    for name, reference_name, frames, damaged, recovery in cases:
        env["NV_TEST_REFERENCE"] = str(out / reference_name)
        env["NV_TEST_VIDEO"] = f"{WIDTH}x{HEIGHT}x{frames}"
        results = decode(name, out, env, args.node, frames)
        expected = [True if damaged is None else not (damaged <= i < recovery) for i in range(frames)]
        if results != expected:
            mismatches = [i for i, value in enumerate(results) if not value]
            wanted = [i for i, value in enumerate(expected) if not value]
            raise AssertionError(f"{name}: mismatched frames {mismatches}, expected {wanted}")
        if damaged is None:
            print(f"{name}: {frames} frames, all exact", flush=True)
        else:
            print(f"{name}: {frames} frames, mismatched {damaged}..{recovery - 1}, "
                  f"recovered at {recovery}", flush=True)


if __name__ == "__main__":
    main()
