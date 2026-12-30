#!/usr/bin/env python3
"""Set Advanced Profile range mapping in the checked FATE entry points."""

from pathlib import Path
import re
import sys

ENTRY = b'\x00\x00\x01\x0e'


def mapping(value):
    if value == '-':
        return '0'
    if value not in '01234567' or len(value) != 1:
        raise ValueError('expected a range value 0-7 or - for disabled')
    return '1' + format(int(value), '03b')


def generate(source, y, uv):
    def rewrite(match):
        # These fixtures end the entry point with two disabled flags
        # followed by the stop bit. Leave every coded picture untouched.
        payload = match[1].replace(b'\x00\x00\x03', b'\x00\x00')
        bits = ''.join(f'{byte:08b}' for byte in payload).rstrip('0')
        if not bits.endswith('001'):
            raise ValueError('expected an unmapped entry point')
        bits = bits[:-3] + mapping(y) + mapping(uv) + '1'
        bits += '0' * (-len(bits) % 8)
        out = bytearray()
        for byte in int(bits, 2).to_bytes(len(bits) // 8, 'big'):
            if byte <= 3 and out.endswith(b'\x00\x00'):
                out.append(3)
            out.append(byte)
        return ENTRY + out

    result, count = re.subn(ENTRY + b'(.*?)(?=\x00\x00\x01)', rewrite, source, flags=re.S)
    if not count:
        raise ValueError('missing entry point')
    return result


if __name__ == '__main__':
    src, dst, y, uv = sys.argv[1:]
    Path(dst).write_bytes(generate(Path(src).read_bytes(), y, uv))
