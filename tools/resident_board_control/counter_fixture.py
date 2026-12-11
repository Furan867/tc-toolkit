#!python3
"""Make a v16 Sandbox with 48 free-running counters and no private inputs."""

import argparse
import json
from pathlib import Path
import struct
import sys

from cramjam import snappy

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from services.sdk_session import BOARD, write_profile_settings


_V16_HEADER = struct.Struct('<qIqqBQHHBHHH')
_COMPONENT = struct.Struct('<HhhBqHHH')
_COUNTER_CONFIG = struct.Struct('<qhqBqqBBHH')
_COUNTER_KIND = 0x26
_COUNTER_COUNT = 48


def counter_board():
    components = []
    for index in range(_COUNTER_COUNT):
        width = (8, 16, 32)[index % 3]
        components.append(_COMPONENT.pack(_COUNTER_KIND, 20 * (index % 8), 12 * (index // 8),
                                          0, 97500 + index, 0, 0, 0))
        components.append(_COUNTER_CONFIG.pack(0, 0, width, 0, -1, -1, 0, 0, 0, 0))
    header = bytes(_V16_HEADER.size)
    payload = header + struct.pack('<q', _COUNTER_COUNT) + b''.join(components) + b'\0' * 8
    return b'\x10' + bytes(snappy.compress_raw(payload))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='new fixture directory')
    args = parser.parse_args()
    try:
        payload = counter_board()
        args.output.mkdir(parents=True)
        profile = args.output / 'profile'
        board = profile / BOARD
        board.parent.mkdir(parents=True)
        board.write_bytes(payload)
        write_profile_settings(profile)
        (args.output / 'case.json').write_text(json.dumps({
            'profile': 'profile', 'expected_source': 'expected.si',
        }, indent=2) + '\n', encoding='utf-8')
    except OSError as problem:
        parser.exit(1, f'{problem}\n')


if __name__ == '__main__':
    main()
