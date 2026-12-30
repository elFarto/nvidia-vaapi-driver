#!/usr/bin/env python3
"""Make a small MPEG-4 Visual RVLC stream with I and P partitions."""
import sys
from pathlib import Path


def packet(bits):
    bits += '0'
    bits += '1' * (-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits) // 8, 'big')


# Simple profile, 352x288, 25 Hz, data_partitioned and reversible_vlc.
stream = bytearray.fromhex('000001b001 000001b58913 00000100 00000120 00c48d8800cd0b04241459')
count = 22 * 18
for frame in range(12):
    predicted = frame % 3 != 0
    stream += bytes.fromhex('000001b6')
    bits = ('01' if predicted else '00') + '01' + f'{frame:05b}' + '11'
    if predicted:
        bits += '0'  # rounding
    bits += '00000100'  # DC threshold and QP 4
    if predicted:
        # fcode 1, coded inter MB, zero motion vector, motion marker
        bits += '001' + '0111' * count + f'{0x1f001:017b}' + '0011' * count
    else:
        # All intra, zero DC differences, DC marker, no AC prediction.
        bits += ('1' + '011' * 4 + '11' * 2) * count + f'{0x6b001:019b}' + '011' * count
    texture = []
    for i in range(count * 4):
        sign = str((i // 4 + frame) % 2)
        if i % 17 == 0:
            texture.append('110' + sign)  # non-final, run 0, magnitude 1
        if (i + frame * 4) % 37 == 0:
            # Escape, marker, last, run 0, marker, magnitude 7, reverse escape.
            texture.append('0000110000001' + f'{7:011b}' + '10000' + sign)
        else:
            texture.append('1011' + sign)  # last, run 0, magnitude 1
    stream += packet(bits + ''.join(texture))
Path(sys.argv[1]).write_bytes(stream)
