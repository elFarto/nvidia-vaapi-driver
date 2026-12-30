"""Generate short MPEG-2 Main Profile streams."""
from pathlib import Path
import re
import subprocess
import sys


def matrix_update():
    # quant_matrix_extension with both matrices in scan order and no
    # separate chroma matrices. The two load flags straddle the first table.
    bits = '0011' + '1' + ''.join(f'{8 + i:08b}' for i in range(64))
    bits += '1' + ''.join(f'{40 - i % 24:08b}' for i in range(64)) + '00'
    return b'\x00\x00\x01\xb5' + int(bits, 2).to_bytes(129, 'big')


def encode(directory, name, *options, alternate=False, update=False, order=None):
    source = 'testsrc2=size=640x360:rate=30'
    if order:
        # Take the two fields from successive instants, not one static frame.
        source = f'testsrc2=size=640x360:rate=60,tinterlace=mode=interleave_{order}'
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-f', 'lavfi',
           '-i', source, '-frames:v', '12', '-an',
           '-c:v', 'mpeg2video', '-threads', '1', '-pix_fmt', 'yuv420p',
           '-g', '12', '-bf', '2', '-q:v', '4', *options, '-f', 'mpeg2video', '-']
    data = bytearray(subprocess.check_output(cmd))
    # Offsets point at the extension id after the start code.
    pictures = [m.end() for m in re.finditer(rb'\x00\x00\x01\xb5(?=[\x80-\x8f])', data)]
    if len(pictures) != 12:
        raise ValueError(f'{name}: expected 12 pictures')
    for p in pictures:
        structure = data[p + 2] & 3
        progressive = bool(data[p + 4] & 0x80)
        top_first = bool(data[p + 3] & 0x80)
        if structure != 3 or progressive != (order is None) or top_first != (order == 'top'):
            raise ValueError(f'{name}: unexpected picture structure or field order')
    if alternate:
        # FFmpeg's -alternate_scan also enables interlaced macroblock syntax.
        # Reinterpret the existing run/level pairs using the alternate scan.
        for p in pictures:
            data[p + 3] |= 0x04
    if update:
        # Change both tables after the first reference pair, before the
        # first slice of the next P picture. Later pictures inherit them.
        pos = data.index(b'\x00\x00\x01\x01', pictures[4])
        data[pos:pos] = matrix_update()
    (directory / f'{name}.m2v').write_bytes(data)


def unit(code, bits):
    size = (len(bits) + 7) // 8
    return b'\0\0\1' + bytes([code]) + int(bits.ljust(size * 8, '0'), 2).to_bytes(size, 'big')


# H.262 Table B-10, magnitude VLC before the sign and residual bits.
MOTION_VLC = (
    '1', '01', '001', '0001', '000011', '0000101', '0000100', '0000011',
    '000001011', '000001010', '000001001', '0000010001', '0000010000',
    '0000001111', '0000001110', '0000001101', '0000001100',
)


def motion_code(delta, f_code=1):
    shift = f_code - 1
    limit = 16 << shift
    # Send the shortest signed difference modulo the predictor range.
    delta = (delta + limit) % (2 * limit) - limit
    if delta == 0:
        return '1'
    magnitude, residual = divmod(abs(delta) - 1, 1 << shift)
    bits = MOTION_VLC[magnitude + 1] + str(int(delta < 0))
    return bits + (f'{residual:0{shift}b}' if shift else '')


def range_picture(time, kind, group, width, parity=None, top_first=False):
    # Different forward/backward ranges expose mistakes in f_code packing.
    field = parity is not None
    horizontal = (1, 3, 5, 6) if width == 640 else (7, 8, 9, 7)
    vertical = (1, 2, 3, 4) if field else (1, 3, 4, 5)
    codes = [(horizontal[group], vertical[group])]
    if kind == 'B':
        backward_x = (2, 4, 6, 5) if width == 640 else (9, 7, 8, 9)
        backward_y = (4, 3, 2, 1) if field else (5, 4, 2, 1)
        codes.append((backward_x[group], backward_y[group]))
    fcode = 0
    for x, y in codes:
        fcode = (fcode << 8) | (x << 4) | y
    if kind == 'P':
        fcode = (fcode << 8) | 0xff
    structure = parity + 1 if field else 3
    payload = bytearray(picture_header(time, kind, structure, top_first, fcode))
    height = 180 if field else 360
    columns = width // 16
    mb = ('001' if kind == 'P' else '10') + ('01' if field else '10')
    for row in range(12 if field else 24):
        bits = '001000'
        previous = [(0, 0)] * len(codes)
        for col in range(columns):
            bits += '1' + mb
            for direction, (fx, fy) in enumerate(codes):
                if field:
                    bits += str(parity ^ direction)
                # Alternate max, min, max at the centre: +1 and -1 cross
                # the signed boundary. Only use both signs where they fit.
                low = (col + direction) % 2
                x_limit, y_limit = 8 << fx, 8 << fy
                x = y = 0
                if col == 0:
                    x = min(x_limit - 1, 2 * (width - 16))
                elif fx == 8:
                    # The two extremes cannot fit side by side. Wrap from
                    # +2047 to -2 at the left edge and -2048 to 0 at the right.
                    if col == 1:
                        x = -2
                    elif col == columns - 2:
                        x = -x_limit
                elif col == columns - 1:
                    x = -min(x_limit, 2 * (width - 16))
                elif abs(col - columns // 2) <= 2 and x_limit <= 32 * min(col, columns - col - 1):
                    x = -x_limit if low else x_limit - 1
                if y_limit <= 2 * min(row * 16, height - row * 16 - 16):
                    y = y_limit - 1 if low else -y_limit
                px, py = previous[direction]
                bits += motion_code(x - px, fx) + motion_code(y - py, fy)
                previous[direction] = x, y
        payload += unit(row + 1, bits)
    return payload


def motion_slices(mode, kind, parity):
    # One slice per macroblock row. Keep all predictions inside the image
    # by moving towards the centre, including the derived dual-prime vectors.
    frame = parity is None
    rows = 24 if frame else 12
    dual = mode == 'dual'
    split = mode == '16x8'
    motion_type = {'dual': '11', '16x8': '10', 'mv': '01'}[mode]
    mb_type = '001' if kind == 'P' else '10'
    payload = bytearray()
    for row in range(rows):
        bits = '001000'  # quantiser_scale_code=4, extra_bit_slice=0
        y = 2 if row < rows // 2 else -2
        for col in range(40):
            bits += '1' + mb_type + motion_type
            # Horizontal motion changes from +1 to -1 half sample at x=320.
            dx = 1 if col == 0 else -2 if col == 20 else 0
            dy = y if col == 0 else 0
            if dual:
                # dmvector VLC: 10 = +1, 11 = -1. Both components vary
                # independently of the primary vector predictors.
                bits += motion_code(dx) + ('10' if col < 20 else '11')
                bits += motion_code(dy) + ('10' if y > 0 else '11')
            else:
                for direction in range(2 if kind == 'B' else 1):
                    for part in range(2 if split or frame else 1):
                        select = (part if frame else parity ^ part) ^ (row & 1) ^ direction
                        # Each direction and 16x8 partition has its own predictor.
                        vertical = dy if part == direction else dy // 2
                        bits += str(select) + motion_code(dx) + motion_code(vertical)
        payload += unit(row + 1, bits)
    return payload


def picture_header(time, kind, structure, top_first=False, fcode=None):
    coding_type = 'IPB'.index(kind) + 1
    motion = '0111' * (coding_type - 1)
    picture = unit(0, f'{time:010b}{coding_type:03b}' + '1' * 16 + motion + '0')
    if fcode is None:
        fcode = {'I': 0xffff, 'P': 0x11ff, 'B': 0x1111}[kind]
    return picture + unit(0xb5, f'1000{fcode:016b}00{structure:02b}{int(top_first)}' + '0' * 9)


def field_streams(directory):
    # FFmpeg encodes interlaced frames but cannot encode field pictures.
    # Intra field slices use the same syntax as progressive half-height I pictures.
    data = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i',
        'testsrc2=size=640x180:rate=30', '-frames:v', '8', '-c:v', 'mpeg2video',
        '-threads', '1', '-g', '1', '-q:v', '4', '-f', 'mpeg2video', '-'])
    pictures = data.split(b'\0\0\1\xb3')[1:]
    slices = [p[p.index(b'\0\0\1\x01'):] for p in pictures]
    if len(slices) != 8:
        raise ValueError('expected eight independent intra pictures')
    prefix = bytearray(data[:data.index(b'\0\0\1\xb8')])
    prefix[prefix.index(b'\0\0\1\xb5') + 5] &= ~8  # progressive_sequence
    for first, order in enumerate(('tff', 'bff')):
        for mode in ('ii', 'ip', 'mv', '16x8', 'dual', 'wrap'):
            opening = 'IP' if mode == 'ip' else 'II'
            # Dual-prime uses consecutive P references without intervening B pictures.
            predicted = [(1, 'PP'), (2, 'PP')] if mode == 'dual' else [(2, 'PP'), (1, 'BB')]
            groups = []
            for group in range(4):
                # Closed GOP with a 30 Hz time code for each three-frame group.
                body = bytearray(unit(0xb8, '0' * 12 + '1' + '0' * 6 + f'{group * 3:06b}10'))
                for time, types in [(0, opening), *predicted]:
                    for second, kind in enumerate(types):
                        parity = first ^ second
                        if kind == 'I':
                            payload = slices[group * 2 + second]
                        elif mode == 'wrap':
                            body += range_picture(time, kind, group, 640, parity)
                            continue
                        elif mode in ('ii', 'ip'):
                            payload = predicted_field(kind, parity, time == 0)
                        else:
                            payload = motion_slices(mode, kind, parity)
                        body += picture_header(time, kind, parity + 1)
                        body += payload
                groups.append(body)
            # VDPAU truncates 360-line field pairs at line 352. Decode the
            # same 12 macroblock rows per field at full height for comparison.
            name = f'field-{mode}-{order}.m2v'
            for height, suffix in [(360, ''), (384, '.ref')]:
                prefix[5:7] = height.to_bytes(2, 'big')  # 640 has zero low width nibble
                (directory / (name + suffix)).write_bytes(b''.join(prefix + g for g in groups))


def predicted_field(kind, parity, local):
    # Field prediction, zero motion. Alternate between the two reference
    # fields by row. An opening I/P pair can only use its own first field.
    payload = bytearray()
    for row in range(12):
        select = 1 - parity if local else parity ^ (row & 1)
        mv = f'{select}11'
        # Macroblock type (forward or bidirectional), motion_type, vectors.
        mb = '00101' + mv if kind == 'P' else '1001' + mv + mv
        payload += unit(row + 1, '001000' + ('1' + mb) * 40)
    return payload


def frame_motion(directory, order, label, width):
    # Retain the interlaced I pictures and GOP headers. Replace
    # the following pictures with explicit field-predicted frame slices.
    data = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i',
        f'testsrc2=size={width}x360:rate=60,tinterlace=mode=interleave_{order}',
        '-frames:v', '12', '-c:v', 'mpeg2video', '-threads', '1', '-g', '3',
        '-flags', '+ildct', '-q:v', '4', '-f', 'mpeg2video', '-'])
    sequence = b'\0\0\1\xb3'
    picture = b'\0\0\1\0'
    groups = []
    for group in data.split(sequence)[1:]:
        end = group.index(picture, group.index(picture) + len(picture))
        groups.append(sequence + group[:end])
    if len(groups) != 4:
        raise ValueError('expected four intra frames')
    stream = bytearray()
    for index, group in enumerate(groups):
        stream += group
        for time, kind in ((2, 'P'), (1, 'B')):
            stream += range_picture(time, kind, index, width, top_first=order == 'top')
    (directory / f'frame-wrap{width}-{label}.m2v').write_bytes(stream)
    if width != 640:
        return
    for mode in ('mv', 'dual'):
        predicted = b''.join(picture_header(t, 'P', 3, order == 'top') +
                             motion_slices(mode, 'P', None) for t in (1, 2))
        (directory / f'frame-{mode}-{label}.m2v').write_bytes(b''.join(g + predicted for g in groups))


def pulldown(directory):
    # One GOP of film frames. temporal_reference gives display order even
    # though the P pictures precede their B pictures in the bitstream.
    source = subprocess.check_output([
        'ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i',
        'testsrc2=size=640x360:rate=24000/1001', '-frames:v', '12',
        '-c:v', 'mpeg2video', '-threads', '1', '-g', '30', '-bf', '2',
        '-q:v', '4', '-f', 'mpeg2video', '-'])
    sequence = source.index(b'\0\0\1\xb3') + 4
    extension = source.index(b'\0\0\1\xb5') + 4
    pictures = {}
    for header in re.finditer(rb'\x00\x00\x01\x00', source):
        ref = int.from_bytes(source[header.end():header.end() + 2], 'big') >> 6
        p = source.index(b'\0\0\1\xb5', header.end()) + 4
        if source[p] >> 4 != 8 or source[p + 2] & 3 != 3 or not source[p + 4] & 0x80:
            raise ValueError('pulldown requires progressive frame pictures')
        pictures[ref] = p
    if sorted(pictures) != list(range(12)):
        raise ValueError('expected one GOP of 12 pictures')

    for pattern in ('32', '23'):
        for order in ('tff', 'bff'):
            data = bytearray(source)
            data[sequence + 3] = (data[sequence + 3] & 0xf0) | 4  # 30000/1001
            data[extension + 1] &= ~8  # interlaced sequence, progressive pictures
            top = order == 'tff'
            for i in range(12):
                repeat = pattern[i % 2] == '3'
                p = pictures[i]
                data[p + 3] = (data[p + 3] & ~0x82) | (top << 7) | (repeat << 1)
                if repeat:
                    top = not top
            (directory / f'pulldown-{pattern}-{order}.m2v').write_bytes(data)

    # With progressive_sequence set, RFF repeats the entire frame once
    # or twice depending on top_field_first.
    data = bytearray(source)
    for i, p in pictures.items():
        data[p + 3] = (data[p + 3] & ~0x82) | (0, 0x02, 0x82)[i % 3]
    (directory / 'repeat-progressive.m2v').write_bytes(data)


def profile_levels(directory):
    # H.262 Tables 8-8 and 8-12. Exercise the height and sample-rate
    # limits separately where the maximum height requires a lower rate.
    for profile, level, size, rate, maxrate, vbv in [
        ('simple', 8, '720x576', 25, '15M', 1835008),
        ('simple', 8, '720x480', 30, '15M', 1835008),
        ('main', 10, '352x288', 30, '4M', 475136),
        ('main', 8, '720x576', 25, '15M', 1835008),
        ('main', 8, '720x480', 30, '15M', 1835008),
        ('main', 6, '1440x1152', 25, '60M', 7340032),
        ('main', 4, '1920x1152', 25, '80M', 9781248),
        ('main', 4, '1920x1080', 30, '80M', 9781248),
    ]:
        name = f'profile-{profile}-level{level}-{size}.m2v'
        subprocess.run([
            'ffmpeg', '-nostdin', '-y', '-v', 'error', '-xerror', '-f', 'lavfi',
            '-i', f'testsrc2=size={size}:rate={rate}', '-frames:v', '12',
            '-c:v', 'mpeg2video', '-threads', '1', '-profile:v', profile,
            '-level:v', str(level), '-pix_fmt', 'yuv420p', '-g', '12',
            '-bf', '0' if profile == 'simple' else '2', '-b:v', maxrate,
            '-maxrate', maxrate, '-bufsize', str(vbv), '-f', 'mpeg2video',
            str(directory / name)], check=True)


def main(directory):
    profile_levels(directory)
    pulldown(directory)
    field_streams(directory)
    intra = ['-intra_matrix', ','.join(str(8 + 3 * (i // 8) + i % 8) for i in range(64))]
    inter = ['-inter_matrix', ','.join(str(12 + i // 8 + 2 * (i % 8)) for i in range(64))]
    nonlinear = ['-non_linear_quant', '1', '-qmax', '28']
    encode(directory, 'intra-matrix', *intra)
    encode(directory, 'inter-matrix', *inter)
    encode(directory, 'matrix-update', update=True)
    encode(directory, 'alternate-scan', alternate=True)
    encode(directory, 'intra-vlc', '-intra_vlc', '1')
    encode(directory, 'nonlinear', *nonlinear)
    for dc in (9, 10):
        encode(directory, f'dc{dc}', '-dc', str(dc))
    encode(directory, 'combined', *intra, *inter, *nonlinear, '-dc', '10',
           '-intra_vlc', '1', alternate=True)

    for order, label in [('top', 'tff'), ('bottom', 'bff')]:
        for width in (640, 1280):
            frame_motion(directory, order, label, width)
        encode(directory, f'ildct-{label}', '-flags', '+ildct', order=order)
        encode(directory, f'ilme-{label}', '-flags', '+ildct+ilme', '-alternate_scan', '1',
               order=order)


if __name__ == '__main__':
    main(Path(sys.argv[1]))
