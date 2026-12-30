#!/usr/bin/env python3
"""Build interlaced BI and pulldown variants of two checksum-pinned FATE streams."""

from pathlib import Path
import sys

FRAME = bytes.fromhex('0000010d')
FIELD = bytes.fromhex('0000010c')


def bits(payload):
    raw = payload.replace(b'\0\0\3', b'\0\0')
    # Keep the stop bit, discard byte alignment before shifting a header.
    return ''.join(f'{byte:08b}' for byte in raw).rstrip('0')


def pack(data):
    data += '0' * (-len(data) % 8)
    out = bytearray()
    for byte in int(data, 2).to_bytes(len(data) // 8, 'big'):
        if byte <= 3 and out.endswith(b'\0\0'):
            out.append(3)
        out.append(byte)
    return bytes(out)


def pulldown(frames, order, cycle, expected):
    # Neither sequence has TFCNTR. TFF/RFF follow FCM and PTYPE or FPTYPE.
    # Write the flags in display order, keeping the original decode order.
    if sorted(order) != list(range(len(frames))):
        raise ValueError('unexpected picture count')
    cadence = []
    for n, index in enumerate(order):
        frame = frames[index]
        if frame[0] >> 6 == 3:
            pos = 5  # field pair, three-bit FPTYPE
        else:
            # Interlace frame, unary PTYPE ending in zero.
            header = f'{frame[0]:08b}'
            if not header.startswith('10'):
                raise ValueError('expected interlaced picture')
            pos = header.index('0', 2) + 1
        shift = 6 - pos
        if (frame[0] >> shift) & 3 != 2:
            raise ValueError('expected TFF without RFF')
        flags = cycle[n % 4]
        frames[index] = bytes([frame[0] ^ ((flags ^ 2) << shift)]) + frame[1:]
        fields = 'TB' if flags & 2 else 'BT'
        cadence.append(fields + (fields[0] if flags & 1 else ''))
    expected.write_text(''.join(fields + '\n' for fields in cadence))


def fields(source, tmp):
    header, *frames = source.split(FRAME)
    if len(frames) != 30 or any(f.count(FIELD) != 1 for f in frames):
        raise ValueError('expected 30 field pairs')
    bottom = [bytes([f[0] ^ 4]) + f[1:] for f in frames]
    (tmp / 'bff.vc1').write_bytes(FRAME.join([header] + bottom))
    (tmp / 'bff.expected').write_text('BT\n' * len(bottom))

    # ST 421 Tables 85-87. Reuse the opening I/P pair's first I field.
    # The common header is 9 bits followed by REFDIST (01) for I/P or
    # BFRACTION (000) for B/B. The second field has no common header.
    original_frames = list(frames)
    intra = bits(original_frames[0].split(FIELD)[0])
    if not intra.startswith('11001100001'):
        raise ValueError('unexpected I/P header')
    payload = intra[11:]
    for n, i in enumerate(range(2, 29, 2)):
        first, second = frames[i].split(FIELD)
        original = bits(first)
        if not original.startswith('11100') or original[9:12] != '000':
            raise ValueError('expected B/B with BFRACTION 1/2')
        pair = (5, 6, 7, 4)[n % 4]  # B/BI, BI/B, BI/BI, B/B
        common = '11' + f'{pair:03b}' + original[5:12]
        first = pack(common + (payload if pair & 2 else original[12:]))
        frames[i] = first + FIELD + (pack(payload) if pair & 1 else second)

    order = [0] + [j for i in range(1, 29, 2) for j in (i + 1, i)] + [29]
    pulldown(frames, order, (2, 3, 0, 1), tmp / 'field-bi.expected')
    (tmp / 'field-bi.vc1').write_bytes(FRAME.join([header] + frames))

    # Complete the FPTYPE coverage with I/I and P/I field pairs.
    ii = list(original_frames)
    first_i = '11' + '000' + intra[5:11] + payload
    ii[0] = pack(first_i) + FIELD + pack(payload)
    (tmp / 'field-ii.vc1').write_bytes(FRAME.join([header] + ii))
    (tmp / 'field-ii.expected').write_text('TB\n' * len(ii))
    pi = list(original_frames)
    p_header = bits(original_frames[1].split(FIELD)[0])
    if not p_header.startswith('110111'):
        raise ValueError('unexpected P/P header')
    first_pi = '11' + '010' + p_header[5:]
    pi[1] = pack(first_pi) + FIELD + pack(payload)
    (tmp / 'field-pi.vc1').write_bytes(FRAME.join([header] + pi))
    (tmp / 'field-pi.expected').write_text('TB\n' * len(pi))


def mixed(source, tmp):
    header, *frames = source.split(FRAME)
    # ST 421 Table 82. Interlace frame I and BI share the same body.
    # Change PTYPE from 110 to 1110 and replace two non-reference Bs.
    intra = bits(frames[0])
    if len(frames) != 13 or not intra.startswith('10110'):
        raise ValueError('expected the original interlace frame I picture')
    bottom = []
    for frame in frames:
        first = frame[0]
        if first >> 6 == 3:
            pos = 5
        else:
            header_bits = f'{first:08b}'
            if not header_bits.startswith('10'):
                raise ValueError('expected interlace picture')
            pos = header_bits.index('0', 2) + 1
        shift = 6 - pos
        if (first >> shift) & 3 != 2:
            raise ValueError('expected TFF without RFF')
        bottom.append(bytes([first ^ (2 << shift)]) + frame[1:])
    (tmp / 'mixed-bff.vc1').write_bytes(FRAME.join([header] + bottom))
    (tmp / 'mixed-bff.expected').write_text('BT\n' * len(bottom))
    for i in (5, 12):
        if frames[i][0] >> 4 != 0b1010:
            raise ValueError('expected interlace frame B picture')
        frames[i] = pack('101110' + intra[5:])
    order = [0] + [j for i in range(1, 13, 3) for j in (i + 1, i + 2, i)]
    pulldown(frames, order, (3, 0, 1, 2), tmp / 'frame-bi.expected')
    (tmp / 'frame-bi.vc1').write_bytes(FRAME.join([header] + frames))


if __name__ == '__main__':
    samples, tmp = map(Path, sys.argv[1:])
    fields((samples / 'SA10143.vc1').read_bytes(), tmp)
    mixed((samples / 'ilaced_twomv.vc1').read_bytes(), tmp)
