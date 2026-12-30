"""Generate MPEG-4 Part 2 and H.263 VA fixtures and damaged variants."""
from collections import Counter
from pathlib import Path
import re
import subprocess
import sys


def ffmpeg(*args):
    subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-xerror', *args], check=True)


def encode_mpeg4(path, *options, frames=16, size='640x360', rate=30, source=None):
    source = source or f'testsrc2=size={size}:rate={rate}'
    ffmpeg('-f', 'lavfi', '-i', source, '-frames:v', str(frames), '-an',
           '-c:v', 'mpeg4', '-threads', '1', '-profile:v', '15', '-bf', '2', '-g', '12',
           '-q:v', '3', '-ps', '0', *options, '-f', 'm4v', '-y', str(path))


def encode_h263(path, q, ps=0, frames=12, size='352x288'):
    ffmpeg('-f', 'lavfi', '-i', f'testsrc2=size={size}:rate=25', '-frames:v', str(frames),
           '-an', '-c:v', 'h263', '-q:v', str(q), '-g', '12', '-ps', str(ps),
           '-f', 'h263', '-y', str(path))


class BitReader:
    def __init__(self, data, pos=0):
        self.data = data
        self.pos = pos

    def bit(self):
        if self.pos >= len(self.data) * 8:
            raise ValueError('truncated bitstream')
        value = (self.data[self.pos // 8] >> (7 - self.pos % 8)) & 1
        self.pos += 1
        return value

    def bits(self, count):
        value = 0
        for _ in range(count):
            value = (value << 1) | self.bit()
        return value

    def marker(self):
        if self.bit() != 1:
            raise ValueError(f'missing marker at bit {self.pos - 1}')


def vol_time_bits(data):
    match = re.search(rb'\x00\x00\x01([\x20-\x2f])', data)
    if not match:
        raise ValueError('missing MPEG-4 VOL')
    br = BitReader(data, (match.start() + 4) * 8)
    br.bits(1)  # random_accessible_vol
    br.bits(8)  # video_object_type_indication
    if br.bit():
        br.bits(4 + 3)
    if br.bits(4) == 15:
        br.bits(16)
    if br.bit():  # vol_control_parameters
        br.bits(2)
        br.bits(1)
        if br.bit():  # vbv_parameters
            br.bits(15); br.marker()
            br.bits(15); br.marker()
            br.bits(15); br.marker()
            br.bits(3); br.marker()
            br.bits(11); br.marker()
            br.bits(15); br.marker()
    shape = br.bits(2)
    if shape == 3:
        br.bits(4)
    else:
        br.marker()
    resolution = br.bits(16)
    br.marker()
    if not resolution:
        raise ValueError('zero VOP time resolution')
    bits = max(1, (resolution - 1).bit_length())
    if br.bit():  # fixed_vop_rate
        br.bits(bits)
    return bits


def parse_vops(data):
    time_bits = vol_time_bits(data)
    result = []
    for match in re.finditer(rb'\x00\x00\x01\xb6', data):
        start = match.start()
        br = BitReader(data, (start + 4) * 8)
        coding_type = br.bits(2)
        modulo = 0
        while br.bit():
            modulo += 1
        br.marker()
        increment = br.bits(time_bits)
        br.marker()
        coded = br.bit()
        rounding_pos = None
        rounding = None
        if coded and coding_type == 1:
            rounding_pos = br.pos
            rounding = br.bit()
        result.append({
            'start': start, 'type': coding_type, 'modulo': modulo,
            'increment': increment, 'coded': coded,
            'rounding_pos': rounding_pos, 'rounding': rounding,
        })
    return result


def patch_rounding(source, target, value):
    data = bytearray(Path(source).read_bytes())
    vops = parse_vops(data)
    count = 0
    for vop in vops:
        pos = vop['rounding_pos']
        if pos is None:
            continue
        mask = 1 << (7 - pos % 8)
        if value:
            data[pos // 8] |= mask
        else:
            data[pos // 8] &= ~mask & 0xff
        count += 1
    if not count:
        raise ValueError(f'{source}: no P-VOP rounding bits')
    Path(target).write_bytes(data)
    return count


PICTURE = re.compile(
    r'qp:(\d+) fc:(\d+),(\d+) ([IPBS]) size:(\d+) pro:(\d+) alt:(\d+) top:(\d+) '
    r'([hq])pel part:(\d+) resync:(\d+) w:(\d+) a:(\d+) rnd:(\d+) vot:(\d+)\s*'
    r'(?:VOLC\s*)?dc:(\d+) ce:\d+/\d+/\d+ time:(-?\d+) tincr:(\d+)')
MODES = set('iIAaDPdgG><XS')


def inspect(path, width=640):
    proc = subprocess.run(
        ['ffmpeg', '-nostdin', '-v', 'debug', '-debug', 'pict+mb_type', '-threads', '1',
         '-i', str(path), '-f', 'null', '-'],
        check=True, capture_output=True, text=True)
    pictures = []
    modes = Counter()
    segmentation = Counter()
    interlacement = Counter()
    maps = 0
    mb_width = (width + 15) // 16
    started = False
    for raw in proc.stderr.splitlines():
        if 'Input #0' in raw:
            started = True
        if not started or '] ' not in raw:
            continue
        content = raw.split('] ', 1)[1]
        match = PICTURE.search(content)
        if match:
            pictures.append({
                'qp': int(match[1]), 'type': match[4], 'progressive': int(match[6]),
                'top_first': int(match[8]), 'quarter': match[9] == 'q',
                # FFmpeg prints 1 - no_rounding; the VA parameter and the
                # descriptor carry no_rounding directly.
                'partitioned': match[10] == '1', 'rounding': 1 - int(match[14]),
                'time': int(match[17]), 'increment': int(match[18]),
            })
            continue
        match = re.match(r'^\s*(\d+)\s(.*)$', content)
        if not match:
            continue
        rest = match[2]
        if len(rest) != 3 * mb_width or not rest or rest[0] not in MODES:
            continue
        maps += 1
        for i in range(0, len(rest), 3):
            modes[rest[i]] += 1
            segmentation[rest[i + 1]] += 1
            interlacement[rest[i + 2]] += 1
    if not pictures or not maps:
        raise ValueError(f'{path}: FFmpeg did not expose picture and macroblock modes')
    return {
        'pictures': pictures, 'modes': modes, 'segmentation': segmentation,
        'interlacement': interlacement, 'maps': maps,
    }


def require(condition, name, message):
    if not condition:
        raise ValueError(f'{name}: {message}')


def check_common(name, info, frames, types='IPB'):
    require(len(info['pictures']) == frames, name,
            f"expected {frames} pictures, saw {len(info['pictures'])}")
    found = {p['type'] for p in info['pictures']}
    require(set(types) <= found, name, f'picture types {sorted(found)} do not cover {types}')
    require(set(types) >= found, name, f'unexpected picture types {sorted(found)}')


def check_rounding(name, path, value, width=640, frames=16):
    info = inspect(path, width)
    check_common(name, info, frames)
    p_values = {p['rounding'] for p in info['pictures'] if p['type'] == 'P'}
    require(len(p_values) == 1 and next(iter(p_values)) == value, name,
            f'P-VOP rounding type set {p_values}, expected {value}')
    return f'{frames} pictures, P-VOP rounding type {value}'


def check_h263(name, path, expected_q, expected_frames):
    data = Path(path).read_bytes()
    frames = []
    for match in re.finditer(rb'\x00\x00[\x80-\x9f]', data):
        start = match.start()
        br = BitReader(data, start * 8)
        try:
            if br.bits(22) != 0x20:
                continue
            br.bits(8)
            if br.bit() != 1 or br.bit() != 0:
                continue
            br.bits(3)
            fmt = br.bits(3)
            if fmt not in (1, 2, 3, 4, 5):
                continue
            br.bits(1 + 1 + 1 + 1 + 1)  # pict_type, UMV, SAC, OBMC, PB
            q = br.bits(5)
            if not q:
                continue
        except ValueError:
            continue
        frames.append((start, q))
    require(len(frames) == expected_frames, name,
            f'expected {expected_frames} H.263 pictures, found {len(frames)}')
    require(all(q == expected_q for _, q in frames), name,
            f'quantizer values {sorted({q for _, q in frames})}, expected {expected_q}')
    return f'{expected_frames} pictures at QP {expected_q}'


def write_h263_escape(path, levels=(128, -129, 135)):
    """One 128x96 I-picture with H.263 extended 11-bit escape levels."""
    bits = []

    def put(count, value):
        bits.append(format(value & ((1 << count) - 1), f'0{count}b'))

    put(22, 0x20)
    put(8, 0)
    put(1, 1); put(1, 0); put(1, 0); put(1, 0); put(1, 0)
    put(3, 1)  # sub-QCIF 128x96
    put(1, 0)  # I picture
    put(1, 0); put(1, 0); put(1, 0); put(1, 0)  # UMV, SAC, OBMC, PB
    put(5, 4)
    put(1, 0); put(1, 0)  # CPM, PEI
    targets = {9: (levels[0], 0), 25: (levels[1], 1), 40: (levels[2], 2)}
    for mb in range(8 * 6):
        if mb in targets:
            level, run = targets[mb]
            put(1, 1)  # intra MCBPC, cbpc 0
            put(5, 0b00010)  # CBPY: luma block 0 coded
            put(8, 136)
            put(7, 0b0000011)  # escape
            put(1, 1)  # last
            put(6, run)
            put(8, 0x80)  # extended-level marker
            high = level // 32
            low = level - high * 32
            if low < 0:
                low += 32
                high -= 1
            put(5, low)
            put(6, high)
            for _ in range(1, 6):
                put(8, 136)
        else:
            put(1, 1)
            put(4, 0b0011)  # CBPY: no coded blocks
            for _ in range(6):
                put(8, 136)
    bits.append('0')
    while sum(map(len, bits)) % 8:
        bits.append('1')
    Path(path).write_bytes(int(''.join(bits), 2).to_bytes(sum(map(len, bits)) // 8, 'big'))


def truncate_last_vop(source, target, fraction):
    data = Path(source).read_bytes()
    vops = parse_vops(data)
    if not vops:
        raise ValueError(f'{source}: no VOPs')
    last = vops[-1]['start']
    end = len(data)
    keep = last + max(8, (end - last) * fraction // 10)
    Path(target).write_bytes(data[:keep])


def damage_fixtures(directory):
    damaged = directory / 'damaged'
    damaged.mkdir(parents=True, exist_ok=True)
    base = damaged / 'mpeg4-base.m4v'
    encode_mpeg4(base, frames=12, size='352x288', rate=25)
    data = base.read_bytes()
    vops = parse_vops(data)
    b_vops = [v for v in vops if v['type'] == 2]
    require(b_vops, 'damage mpeg4', 'no B-VOP in source')
    target = b_vops[0]
    index = vops.index(target)
    end = vops[index + 1]['start'] if index + 1 < len(vops) else len(data)
    corrupt = bytearray(data)
    for i in range(target['start'] + 16, end - 4, 11):
        corrupt[i] ^= 0x5a
    (damaged / 'corrupt-b.m4v').write_bytes(corrupt)
    truncate_last_vop(base, damaged / 'truncate-last.m4v', 6)
    # A second, independently damaged B-VOP keeps the references intact.
    # The complete stream is also retained for header inspection.
    h263 = damaged / 'h263-base.h263'
    encode_h263(h263, 4, ps=0)
    hdata = h263.read_bytes()
    positions = [m.start() for m in re.finditer(rb'\x00\x00[\x80-\x9f]', hdata)]
    if len(positions) < 2:
        raise ValueError('damage H.263: too few pictures')
    last = positions[-1]
    (damaged / 'truncate-last.h263').write_bytes(
        hdata[:last + max(8, (len(hdata) - last) * 5 // 10)])
    corrupt_h = bytearray(hdata)
    frame = positions[3]
    next_frame = positions[4]
    for i in range(frame + 20, min(next_frame - 2, len(corrupt_h)), 13):
        corrupt_h[i] ^= 0xff
    (damaged / 'corrupt.h263').write_bytes(corrupt_h)

    partitioned = damaged / 'partitioned-base.m4v'
    ffmpeg('-f', 'lavfi', '-i', 'testsrc2=size=352x288:rate=25', '-frames:v', '12', '-an',
           '-c:v', 'mpeg4', '-threads', '1', '-profile:v', '0', '-q:v', '4', '-g', '12',
           '-data_partitioning', '1', '-ps', '0', '-f', 'm4v', '-y', str(partitioned))
    truncate_last_vop(partitioned, damaged / 'partitioned-truncate.m4v', 6)

    rvlc = damaged / 'rvlc-base.m4v'
    subprocess.run([sys.executable, str(Path(__file__).resolve().parents[2] /
                                        'tests/gen-mpeg4-rvlc.py'), str(rvlc)], check=True)
    truncate_last_vop(rvlc, damaged / 'rvlc-truncate.m4v', 6)


def main(directory):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    summary = []

    def report(name, text):
        print(f'{name}: {text}')
        summary.append((name, text))

    streams = [
        ('acpred', 640, 16, 'IPB', ['-flags', '+aic'], 'acpred'),
        ('fourmv', 640, 16, 'IPB', ['-flags', '+mv4'], 'fourmv'),
        ('qpel', 640, 16, 'IPB', ['-flags', '+qpel'], 'qpel'),
        ('combined', 640, 16, 'IPB', ['-flags', '+aic+qpel+mv4'], 'all'),
        ('partitioned-tools', 640, 16, 'IPB',
         ['-flags', '+aic+qpel+mv4', '-data_partitioning', '1', '-ps', '1400', '-mpeg_quant', '1'],
         'partitioned'),
    ]
    for name, width, frames, types, options, feature in streams:
        path = directory / f'{name}.m4v'
        encode_mpeg4(path, *options, frames=frames)
        info = inspect(path, width)
        check_common(name, info, frames, types)
        details = []
        if feature in ('acpred', 'all'):
            require(info['modes']['A'] > 0, name, 'no AC-predicted macroblocks')
            details.append(f"AC prediction {info['modes']['A']} MBs")
        if feature in ('fourmv', 'all'):
            require(info['segmentation']['+'] > 0, name, 'no four-vector macroblocks')
            details.append(f"four-vector {info['segmentation']['+']} MBs")
        if feature in ('qpel', 'all'):
            require(all(p['quarter'] for p in info['pictures']), name,
                    'quarter-pel not set on every picture')
            details.append('quarter-pel header')
        if feature == 'partitioned':
            require(all(p['partitioned'] for p in info['pictures']), name,
                    'VOL data-partitioned flag missing')
            details.append('data-partitioned VOL with I/P/B pictures')
        if feature == 'all' or feature == 'partitioned':
            require(info['modes']['A'] > 0 and info['segmentation']['+'] > 0, name,
                    'combined modes missing')
            require(all(p['quarter'] for p in info['pictures']), name, 'qpel missing')
        if feature == 'all':
            require(all(info['modes'][c] > 0 for c in 'D><X'), name,
                    'B direct/forward/backward/bidirectional coverage missing')
            details.append('B direct/forward/backward/bidirectional')
        report(name, f'{frames} pictures, ' + ', '.join(details))

    rounding_source = directory / 'rounding-source.m4v'
    encode_mpeg4(rounding_source, '-flags', '+qpel', frames=16)
    for value in (0, 1):
        path = directory / f'round{value}.m4v'
        patch_rounding(rounding_source, path, value)
        report(f'round{value}', check_rounding(f'round{value}', path, value))
    rounding_source.unlink()

    for order, field_order in (('tff', 'tt'), ('bff', 'bb')):
        name = f'field-tools-{order}'
        path = directory / f'{name}.m4v'
        encode_mpeg4(
            path, '-vf', f'tinterlace=mode=interleave_{"top" if order == "tff" else "bottom"}',
            '-flags', '+aic+mv4+qpel+ildct+ilme', '-field_order', field_order, frames=16)
        info = inspect(path, 640)
        check_common(name, info, 16, 'IPB')
        require(all(p['progressive'] == 0 for p in info['pictures']), name,
                'pictures are progressive')
        require(info['modes']['A'] > 0 and info['segmentation']['+'] > 0, name,
                'AC prediction or four-vector missing')
        require(all(p['quarter'] for p in info['pictures']), name, 'quarter-pel missing')
        require(info['interlacement']['='] > 0, name, 'no interlaced-DCT macroblocks')
        report(name, f"16 interlaced pictures, AC prediction {info['modes']['A']} MBs, "
                     f"four-vector {info['segmentation']['+']} MBs")

    for q in (9, 12, 20, 31):
        name = f'h263-q{q}'
        path = directory / f'{name}.h263'
        encode_h263(path, q, ps=0)
        report(name, check_h263(name, path, q, 12))
    name = 'h263-q20-gob'
    path = directory / f'{name}.h263'
    encode_h263(path, 20, ps=1200)
    report(name, check_h263(name, path, 20, 12) + ' with GOB headers')

    path = directory / 'h263-escape.h263'
    write_h263_escape(path)
    report('h263-escape', check_h263('h263-escape', path, 4, 1) + ', extended 11-bit escapes')

    damage_fixtures(directory)
    print('damaged: corrupt B-VOP, truncated MPEG-4/H.263/partitioned/RVLC streams')


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('usage: mpeg4.py OUTPUT_DIR')
    main(sys.argv[1])
