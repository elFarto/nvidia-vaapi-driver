#!/usr/bin/env python3
"""Generate bottom-first PAFF variants of the checksum-pinned FATE clips."""

from pathlib import Path
import re
import subprocess
import sys

# frame_num bits, slices per field, field pairs, frame-coded pictures.
# These four streams have no separate colour plane or slice extensions.
FIXTURES = {
    'Sharp_MP_PAFF_1r2.jvt': (16, 1, 8, 7),
    'Sharp_MP_PAFF_2.jvt': (16, 1, 8, 7),
    'slice2_field_aurora4.264': (8, 2, 50, 0),
    'twofields_packet.mp4': (9, 1, 147, 0),
}


def flip_bit(nal, pos):
    byte, bit = divmod(pos, 8)
    # The pinned headers need no emulation prevention through this bit.
    # Refuse a change that would introduce a start code or escape sequence.
    if b'\x00\x00\x03' in nal[:byte + 1]:
        raise ValueError('unexpected escape before field flag')
    nal[byte] ^= 0x80 >> bit
    if re.search(b'\x00\x00[\x00-\x03]', nal[byte - 2:byte + 3]):
        raise ValueError('field edit would require re-escaping the NAL')


def generate(source, output):
    frame_bits, slices, pairs, frames = FIXTURES[source.name]
    # Remove picture timing SEI that describes the original field order.
    data = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-i', source, '-map', '0:v:0',
        '-c', 'copy', '-bsf:v', 'h264_mp4toannexb,filter_units=remove_types=6',
        '-f', 'h264', '-',
    ])
    parts = re.split(b'(\x00\x00\x00?\x01)', data)
    field_slices = frame_count = 0
    for i in range(2, len(parts), 2):
        nal = bytearray(parts[i])
        kind = nal[0] & 31
        bits = ''.join(f'{byte:08b}' for byte in nal[:8])
        if kind == 7 and frames:
            # Sharp uses POC type 1. Change offset_for_top_to_bottom_field
            # from +1 to -1 (signed Exp-Golomb 010 -> 011). The POC type 0
            # streams already give the earlier field the smaller POC.
            if bits[40:43] != '010' or bits[51:54] != '010':
                raise ValueError('unexpected Sharp SPS')
            flip_bit(nal, 53)
        elif kind in (1, 5):
            # Skip the NAL header, first_mb_in_slice, slice_type, PPS id
            # and frame_num. Only field pictures carry bottom_field_flag.
            pos = 8
            for _ in range(3):
                pos += 2 * (bits.index('1', pos) - pos) + 1
            pos += frame_bits
            if bits[pos] == '0':
                frame_count += 1
                continue
            if int(bits[pos + 1]) != (field_slices // slices) % 2:
                raise ValueError('expected top-first field pairs')
            flip_bit(nal, pos + 1)
            field_slices += 1
        parts[i] = nal
    if field_slices != pairs * 2 * slices or frame_count != frames:
        raise ValueError('unexpected number of field or frame slices')
    output.write_bytes(b''.join(parts))


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
