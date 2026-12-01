"""Read the fixed PE and archived requests without running the game."""
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
from collections import Counter, defaultdict
from itertools import product

ROOT = Path(sys.argv[1]) if len(sys.argv) > 1 else Path.cwd()
HERE = Path(__file__).resolve().parent
EXE_HASH = '8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21'
HEADER = struct.Struct('<8s6Q')
RECORD_SIZE = 0x238
PORT_SIZE = 0x50
BLOCK = re.compile(r'^\s*// (\d+) (com_\w+) (-?\d+) (?:LATE )?(-?\d+)(?:\s|$)')


def q(data, offset):
    return struct.unpack_from('<Q', data, offset)[0]


def pe_table():
    image = (ROOT / 'tmp/bench-sim/feedback-live-03/game/Turing Complete.exe').read_bytes()
    assert hashlib.sha256(image).hexdigest() == EXE_HASH
    pe = struct.unpack_from('<I', image, 0x3c)[0]
    count, size = (struct.unpack_from('<H', image, pe + i)[0] for i in (6, 20))
    base = q(image, pe + 24 + 24)
    table = 0x140534a60
    for number in range(count):
        section = pe + 24 + size + 40 * number
        _, rva, raw_size, raw = struct.unpack_from('<4I', image, section + 8)
        if rva <= table - base <= rva + raw_size - 105 * 4:
            offsets = struct.unpack_from('<105i', image, raw + table - base - rva)
            result = [table + offset for offset in offsets]
            assert len(set(result)) == 78 and result.count(0x140227e30) == 26
            (HERE / 'dispatch.tsv').write_text(
                'kind\ttarget\n' + ''.join(f'{i}\t{va:#x}\n' for i, va in enumerate(result)),
                encoding='utf-8',
            )
            return result
    raise AssertionError('dispatch table missing')


def parse_archive(name, events, expected):
    folder = ROOT / 'tmp/si-feedback' / name / 'request'
    meta = json.loads((folder / 'collect.json').read_text(encoding='utf-8'))
    assert meta['exe_sha256'] == EXE_HASH
    data = {}
    headers = []
    for event in events:
        blob = (folder / f'e-{event}.bin').read_bytes()
        magic, session, pid, request, tid, seq, phase = HEADER.unpack_from(blob)
        assert magic == b'TCSTRM04' and seq == event and phase not in data
        headers.append((session, pid, request, tid))
        data[phase] = blob[HEADER.size:]
    assert len(set(headers)) == 1
    pre, gen = data[2], data[3]
    n = q(gen, 80)
    assert n == expected and q(pre, 24) == q(pre, 24 + 0x80) == n
    assert len(pre) == 24 + 192 + n * RECORD_SIZE
    ports_at = 96 + n * RECORD_SIZE
    records = [gen[p:p + RECORD_SIZE] for p in range(96, ports_at, RECORD_SIZE)]
    ports = {}
    pos = ports_at
    while pos < len(gen):
        index, side, partial, count = struct.unpack_from('<IBBH', gen, pos)
        pos += 12
        assert index < n and side in (0, 1) and partial == 0
        assert count == q(records[index], 0x30 + 0x10 * side)
        assert (index, side) not in ports and pos + count * PORT_SIZE <= len(gen)
        ports[index, side] = [gen[p:p + PORT_SIZE] for p in range(pos, pos + count * PORT_SIZE, PORT_SIZE)]
        pos += count * PORT_SIZE
    assert pos == len(gen) and len(ports) == 2 * n
    source = (folder / 'request.si').read_bytes()
    assert source == data[8] == data[9]
    assert source.startswith(data[5]) and source.startswith(data[7])
    assert b'def mode_run(' not in data[5] and b'def mode_run(' in data[7]
    assert b'if in_scope("check_output")' not in data[7].split(b'def mode_run(', 1)[1]
    assert b'cycle += 1 // Do this late' in source[len(data[7]):]
    if name.startswith('counter'):
        assert b'if in_scope("check_output")' in source[len(data[7]):]
    lines = source.decode('utf-8').splitlines()
    starts = [next(i for i, line in enumerate(lines) if line.startswith(f'def mode_{mode}('))
              for mode in ('refresh', 'run')]
    blocks = []
    for start, end in zip(starts, starts[1:] + [len(lines)]):
        items = {}
        for lineno in range(start, end):
            match = BLOCK.match(lines[lineno])
            if match:
                index, kind, width, permanent = match.groups()
                index = int(index)
                assert struct.unpack_from('<q', records[index], 8)[0] == int(permanent)
                assert index not in items
                items[index] = (kind, lineno + 1, int(width))
        blocks.append(items)
    assert len(blocks[0]) == n and tuple(blocks[0]) == tuple(blocks[1])
    ids = [struct.unpack_from('<q', rec, 8)[0] for rec in records]
    print(f'{name}: request={headers[0][2]} N={n} ids(+/0/-)='
          f'{sum(x > 0 for x in ids)}/{ids.count(0)}/{sum(x < 0 for x in ids)} '
          f'ports={len(ports)} pins={sum(map(len, ports.values()))} '
          f'blocks(refresh/run)={len(blocks[0])}/{len(blocks[1])} bytes={len(source)}')
    for phase in sorted(data):
        body = data[phase]
        print(f'  phase={phase} len={len(body)} sha256={hashlib.sha256(body).hexdigest()}')
    print(f'  missing run blocks={sorted(set(range(n)) - blocks[1].keys())}')
    for index, pid in enumerate(ids):
        if pid < 0:
            assert -pid in ids
            print(f'  LATE {ids.index(-pid)} -> {index} {blocks[1][index][:2]}')
    return records, ports, lines, starts, blocks


def topology(label, archive, indices, net):
    records, ports, lines, starts, blocks = archive
    groups = defaultdict(list)
    for (index, side), pin_rows in ports.items():
        for pin, row in enumerate(pin_rows):
            groups[q(row, 8)].append((index, side, pin, row))
    print(f'{label}: port +8 value {net} members')
    for index, side, pin, row in groups[net]:
        print(f'  {index}:{"out" if side else "in"}:{pin} '
              f'fields={tuple(q(row, i) for i in range(0, 0x50, 8))}')
    print(f'{label}: selected blocks; port tuple = (+8,+10,+18byte,+20,+38)')
    for index in indices:
        descriptors = [[(q(row, 8), q(row, 16), row[24], q(row, 32), q(row, 56))
                        for row in ports[index, side]] for side in (0, 1)]
        print(f'  index={index} kind={records[index][0]} {blocks[1].get(index)} {descriptors}')
    return groups


def bus_and_feedback(counter):
    _, _, lines, _, blocks = counter
    run = blocks[1]
    assert run[49][1] < run[48][1] < run[47][1] < run[50][1]
    expected = {
        4: ['#SIMULATION_STATE + 382', '#SIMULATION_STATE + 383', 'var vid260'],
        49: ['var vid295 = U1 0', 'var and_field_id295', 'vid295 |='],
        48: ['vid295 |=', 'and_field_id295 &='],
        47: ['vid295 > and_field_id295', 'halt()', 'zid295 = vid295 >= and_field_id295'],
        50: ['vid278', 'vid295'],
        5: ['(U1 vid378) & 1 == 0 ? (U8 vid374) : (U8 vid376)'],
        52: ['store(#SIMULATION_STATE + 382', 'vid380'],
    }
    limits = sorted([line for _, line, _ in run.values()] + [len(lines) + 1])
    for index, needles in expected.items():
        start = run[index][1]
        end = limits[limits.index(start) + 1]
        text = '\n'.join(lines[start:end - 1])
        assert all(needle in text for needle in needles), (index, text)
    assert run[4][1] < run[21][1] < run[5][1] < run[52][1]
    refresh = '\n'.join(lines[blocks[0][49][1]:blocks[0][48][1]])
    assert 'sim_short_circuit_any_top_level_wire_id, U64 136' in refresh
    assert 'SIMULATION_STATE + 294' in refresh
    for width in (1, 2, 4):
        mask = (1 << width) - 1
        for length in range(4):
            for drivers in product(range(mask + 1), repeat=length):
                bit_or, bit_and = 0, mask
                for value in drivers:
                    bit_or |= value
                    bit_and &= value
                assert (bit_or > bit_and) == (len(set(drivers)) > 1)
                assert (bit_or >= bit_and) == bool(drivers)
    pending = 7
    for new_value in (21, 184, 45):
        old = pending
        cache = old
        pending = new_value
        assert cache == old
        print(f'  delay model: run output={old} following refresh output={cache} pending={pending}')
    print('  bus model: exhaustive enabled values for U1/U2/U4, 0 to 3 drivers; all assertions hold')


def main():
    dispatch = pe_table()
    counter = parse_archive('counter-v6-02b', range(34, 44), 53)
    rv = parse_archive('rv32im-v6-02', range(12, 22), 692)
    groups = topology('Counter', counter, (4, 5, 12, 21, 47, 48, 49, 50, 52), 295)
    assert q(counter[1][(5, 1)][0], 8) == q(counter[1][(52, 0)][0], 8)
    assert len([row for row in groups[295] if row[1] == 1]) == 7
    groups = topology('RV32IM', rv, (3, 28, 54, 55, 56, 77, 290), 2154)
    assert [row[0] for row in groups[2154] if row[1] == 1] == [3, 28, 54, 55, 56]
    assert [q(row[3], 0x48) for row in groups[2154] if row[1] == 1] == [142] * 5
    assert {(q(row[3], 8), q(row[3], 16), row[3][24]) for row in groups[2154]} == {(2154, 4, 1)}
    assert [q(row[3], 0x48) for row in groups[2154] if row[1] == 0] == [0, 142]
    topology('RV32IM AND/register', rv, (50, 373, 688), 766)
    for archive in (counter, rv):
        matches = defaultdict(set)
        for index, (name, _, _) in archive[4][1].items():
            matches[archive[0][index][0]].add(name)
        assert all(len(names) == 1 for names in matches.values())
        print('  kinds:', ', '.join(f'{kind}:{next(iter(names))}@{dispatch[kind]:#x}'
                                    for kind, names in sorted(matches.items()) if kind < len(dispatch)))
    bus_and_feedback(counter)
    print('PASS')


if __name__ == '__main__':
    main()
