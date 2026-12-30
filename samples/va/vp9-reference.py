"""Build a two-display Profile 0 IVF with a hidden resized picture."""
import re
import struct
import subprocess
import sys
from pathlib import Path


def packets(path, count):
    data = Path(path).read_bytes()
    trace = subprocess.run(
        ["ffmpeg", "-nostdin", "-loglevel", "verbose", "-i", path, "-frames:v",
         str(count), "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"],
        check=True, stderr=subprocess.PIPE, text=True).stderr
    ends = re.findall(r"(\d+)\s+header_size_in_bytes\s+[01]+ =", trace)
    offset = 32
    result = []
    for end in ends[:count]:
        size, = struct.unpack_from("<I", data, offset)
        frame = data[offset + 12:offset + 12 + size]
        bits = int(end) + 16
        length = (bits + 7) // 8
        header = "".join(f"{byte:08b}" for byte in frame[:length])[:bits]
        result.append((header, frame[length:]))
        offset += 12 + size
    return data[:32], result


def pack(header, payload):
    padded = header + "0" * (-len(header) % 8)
    return int(padded, 2).to_bytes(len(padded) // 8, "big") + payload


def build(source, reference, dest):
    ivf, (key, inter) = packets(source, 2)
    _, ((header, payload),) = packets(reference, 1)
    # Profile 0, error resilient. Intra-only implies the color configuration
    # and adds an explicit refresh mask after the sync code. Refresh LAST.
    assert header[:8] == "10000011"
    hidden = pack("100001011" + header[8:32] + "00000001" + header[36:], payload)
    header, payload = inter
    # With error resilience the three reference indices start at bit 16.
    assert header[:8] == "10000111" and header[16:19] == "000" and header[28] == "1"
    width, height = struct.unpack_from("<HH", ivf, 12)
    explicit = f"000{width-1:016b}{height-1:016b}"
    shown = pack(header[:28] + explicit + header[29:], payload)
    write_pair(dest, ivf, key, hidden, shown)


def history(source, refresh, dest):
    ivf, (key, first, second) = packets(source, 3)
    assert struct.unpack_from("<HH", ivf, 12) == (128, 72)

    def inter(frame, width, height, hidden):
        header, payload = frame
        # Non-resilient inter, LAST slot 0 supplies the size. Preserve the
        # 8x8 grid and entropy payload while spelling out the new dimensions.
        assert header[:10] == "1000011000" and header[10:21] == "00000001000"
        assert header[30] == "1"
        explicit = f"000{width-1:016b}{height-1:016b}"
        header = header[:30] + explicit + header[31:]
        if hidden:
            # Clear show_frame, insert intra_only=0, optionally refresh LAST.
            header = header[:6] + "000" + header[8:10] + f"{int(refresh):08b}" + header[18:]
        return pack(header, payload)

    write_pair(dest, ivf, key, inter(first, 124, 68, True), inter(second, 128, 72, False))


def write_pair(dest, ivf, key, hidden, shown):
    # Group both pictures into one display packet using a VP9 superframe index.
    size_bytes = (max(len(hidden), len(shown)).bit_length() + 7) // 8
    marker = bytes([0xc1 | ((size_bytes - 1) << 3)])
    index = marker + b"".join(len(f).to_bytes(size_bytes, "little") for f in (hidden, shown)) + marker
    with Path(dest).open("wb") as out:
        out.write(ivf[:24] + struct.pack("<I", 2) + ivf[28:])
        for pts, frame in enumerate((pack(*key), hidden + shown + index)):
            out.write(struct.pack("<IQ", len(frame), pts))
            out.write(frame)


if __name__ == "__main__":
    if sys.argv[1] == "--history":
        history(*sys.argv[2:])
    else:
        build(*sys.argv[1:])
