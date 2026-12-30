#!/usr/bin/env python3
"""Insert progressive B and BI pictures into the checked SA00050 FATE stream."""

from pathlib import Path
import sys

FRAME = b'\x00\x00\x01\x0d'
MBS = 20 * 15


def escape(bits):
    bits += '0' * (-len(bits) % 8)
    out = bytearray()
    for byte in int(bits, 2).to_bytes(len(bits) // 8, 'big'):
        if byte <= 3 and out.endswith(b'\x00\x00'):
            out.append(3)
        out.append(byte)
    return bytes(out)


def b_picture(fraction, macroblocks):
    # SA00050 has pulldown, implicit quantization and no extended MV or DQUANT.
    header = '10' + '00' + '1' + fraction  # B, RPTFRM, RNDCTRL, BFRACTION
    header += '01010' + '1'               # PQINDEX 10, quarter-sample motion
    header += '00000' * 2                 # Raw DIRECTMB and SKIPMB
    header += '0000' + '00'               # MV/CBP tables and AC/DC syntax
    return escape(header + macroblocks + '1')


def generate(source):
    headers, intra, *anchors = source.split(FRAME)
    # Progressive I and BI share the intra payload. Replace the unary
    # picture type, then realign the final stop bit and re-escape.
    raw = intra.replace(b'\x00\x00\x03', b'\x00\x00')
    bits = ''.join(f'{byte:08b}' for byte in raw)
    if not bits.startswith('110') or len(anchors) != 29:
        raise ValueError('expected the original SA00050 stream')
    bi = escape('1110' + bits[3:].rstrip('0'))

    # Skipped macroblocks have no residual. Direct prediction exercises
    # the future anchor's co-located vectors on both sides of a BI picture.
    first = b_picture('011', '11' * MBS)  # 1/4
    last = b_picture('100', '11' * MBS)   # 3/4
    # Non-direct, skipped, followed by the motion direction VLC.
    mixed = b_picture('000', ('010' + '0110' + '0111') * (MBS // 3))
    frames = [headers, intra]
    groups = 0
    for anchor in anchors:
        frames.append(anchor)
        if anchor[0] < 128:  # coded P, leave skipped anchors intact
            frames.extend((first, bi if groups % 2 == 0 else mixed, last))
            groups += 1
    if groups != 14:
        raise ValueError('unexpected number of coded P pictures')
    return FRAME.join(frames)


if __name__ == '__main__':
    Path(sys.argv[2]).write_bytes(generate(Path(sys.argv[1]).read_bytes()))
