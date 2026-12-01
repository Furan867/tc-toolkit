#!python3
"""Emit and check both shared run plans for the archived Counter request 4."""

import argparse
import hashlib
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'simplexc' / 'tools'))
from check_counter_archive import (
    NEW_STATE,
    OLD_CACHE,
    REQUEST,
    SOURCE_SHA,
    CounterArchive,
    archive_input,
    check_archive,
    require,
)

SNAPSHOT_SHA = '344527f988cdbe47a1ff33589adf7aa0a72d601a4c6b49964015b3df786df173'
SET_RECORD = 1
VALUE_RECORD = 2
OUTPUT_RECORD = 3
DELAY_EARLY = 4
DELAY_LATE = 52
PACK_RECORD = 19
PACK_NET = 374
STATE_SLOT = 0
CACHE_SLOT = 1


def prepare(archive: CounterArchive) -> tuple[str, list[str]]:
    require(archive.snapshot_sha == SNAPSHOT_SHA, 'M2 packet differs from reviewed request 4')
    capture = archive.capture
    source = archive.source
    outside = source[:archive.start] + source[archive.stop:]
    # The original name identifies the only moved definition for boundary review.
    # New value names are reserved in the preserved byte ranges.
    require(not re.search(rb'\b(vid374|runv\d+)\b', outside),
            'unexpected reader of moved value or generated-name collision')
    packed_ports = [p for p in archive.ports if p['net'] == PACK_NET]
    require([(p['node'], p['pin']) for p in packed_ports if p['direction'] == 'out']
            == [(PACK_RECORD, 0)], 'reviewed pack driver missing')
    audit = reference_audit(archive.actions)
    packet = [
        'prepared_run 1',
        f'identity {capture["exe_sha256"]} counter {capture["session_id"]} '
        f'{capture["pid"]} {REQUEST} {SOURCE_SHA}',
        'observed_region',
        f'records {len(archive.records)}',
        *(f'{r["index"]} {r["kind"]} {r["permanent_id"]}' for r in archive.records),
        f'ports {len(archive.ports)}',
        *(f'{p["node"]} {p["direction"]} {p["pin"]} {p["net"]} {p["bits"]}'
          for p in archive.ports),
        'slots 2',
        f'{STATE_SLOT} {NEW_STATE}',
        f'{CACHE_SLOT} {OLD_CACHE}',
        f'actions {len(archive.actions)}',
        *(f'{record} {"late" if late else "early"}' for record, late, _ in archive.actions),
        f'level_set {SET_RECORD} 0',
        f'level_value {VALUE_RECORD} 1',
        f'level_output {OUTPUT_RECORD}',
        f'delay {DELAY_EARLY} {DELAY_LATE} {STATE_SLOT} {CACHE_SLOT}',
        f'demand_pack {PACK_RECORD} 1',
        'end',
    ]
    return '\n'.join(packet) + '\n', audit


def reference_audit(actions: list[tuple[int, bool, list[str]]]) -> list[str]:
    """Check the bindings against the original in observed action order."""
    audit = []
    for record, late, body in actions:
        require(late == (record == DELAY_LATE), f'unverified phase at {record}')
        if not body:
            audit.append(f'EMPTY {record}')
        for i, line in enumerate(body):
            replay = re.fullmatch(r'input_replay\[(\d+)\] = U64 level_input\.(set|value)', line)
            if replay:
                audit.append(f'REPLAY {record} {replay[1]}')
                expected_field = {SET_RECORD: 'set', VALUE_RECORD: 'value'}.get(record)
                require(replay[2] == expected_field, f'bad replay field at {record}')
            conflict = re.fullmatch(r'if vid(\d+) > and_field_id\1 \{', line)
            if conflict:
                net = conflict[1]
                require(body[i + 1:i + 4] == [
                    'halt()', '}', f'let zid{net} = vid{net} >= and_field_id{net}',
                ], f'bad conflict/validity sequence at {record}')
                audit.append(f'BUS {record} {net}')
        if record == DELAY_EARLY:
            require(len(body) >= 3 and f'load(<U8>, #SIMULATION_STATE + {NEW_STATE})' in body[0]
                    and body[1].startswith(f'store(#SIMULATION_STATE + {OLD_CACHE}, value_{record})'),
                    'unexpected early delay read/cache order')
            audit.append(f'DELAY {record} read cache')
        elif record == DELAY_LATE:
            require(len(body) == 1 and body[0].startswith(f'store(#SIMULATION_STATE + {NEW_STATE},'),
                    'unexpected late delay commit')
            audit.append(f'DELAY {record} commit')
        elif record == PACK_RECORD:
            require(len(body) == 1 and body[0].startswith(f'var vid{PACK_NET} = U8 '),
                    'unexpected pack')
            audit.append(f'PACK {record} {PACK_NET}')
        elif record == OUTPUT_RECORD:
            require(len(body) == 2 and body[0].startswith('level_output.output = U8 ')
                    and body[1] == 'level_output.output_is_z = false', 'unexpected output field order')
            audit.append(f'OUTPUT {record}')
    return audit


def check_pack_region(original: bytes, demand: bytes, value: bytes) -> None:
    definition = rb'let runv' + value + rb' = U8 \([^\n]+\)'
    pack = re.findall(definition, original)
    require(len(pack) == 1 and demand.count(pack[0]) == 1, 'pack differs between emitted regions')
    set_binding = re.fullmatch(rb'let (runv\d+) = U1 \(level_input\.set\)', original.splitlines()[0])
    value_binding = re.search(rb'(?m)^let (runv\d+) = U8 \(level_input\.value\)$', original)
    require(set_binding and value_binding, 'missing Set/Value binding in original region')
    require(re.search(rb'if ' + set_binding[1] + rb' != 0 \{\n    (runv\d+) = ' + value_binding[1]
                      + rb'\n\} else \{\n    ' + re.escape(pack[0])
                      + rb'\n    \1 = runv' + value + rb'\n\}', demand),
            'pack is not in the Set=0 branch')
    print('PASS original evaluates one pack per tick, demand evaluates it only at Set=0 (emitted SI)')


def check_bad_packet(bridge: Path, work: Path, packet: str, diagnostic: str) -> None:
    prepared = work / 'bad-prepared.txt'
    original = work / 'bad-original-region.si'
    demand = work / 'bad-demand-region.si'
    prepared.write_text(packet, encoding='ascii', newline='\n')
    result = subprocess.run([bridge, prepared, original, demand], capture_output=True,
                            text=True, timeout=20)
    require(result.returncode != 0 and diagnostic in result.stderr
            and not original.exists() and not demand.exists(),
            f'bad packet did not fail before emission: {result.stdout}{result.stderr}')
    print(f'PASS rejected bad packet: {result.stderr.strip()}')


def check_board_label(
    bridge: Path, work: Path, packet: str, original: bytes, demand: bytes,
) -> None:
    prepared = work / 'alternate-board-prepared.txt'
    original_region = work / 'alternate-board-original-region.si'
    demand_region = work / 'alternate-board-demand-region.si'
    alternate = packet.replace(' counter ', ' alternate_board ', 1)
    require(alternate != packet, 'missing board label in prepared packet')
    prepared.write_text(alternate, encoding='ascii', newline='\n')
    result = subprocess.run(
        [bridge, prepared, original_region, demand_region],
        capture_output=True, text=True, timeout=20,
    )
    require(result.returncode == 0,
            f'alternate board label failed: {result.stderr}')
    require(original_region.read_bytes() == original
            and demand_region.read_bytes() == demand,
            'board label changed an emitted region')
    print('PASS alternate board label produced byte-identical regions')


def check_bridge(archive_path: Path, work: Path, bridge: Path) -> None:
    archive = archive_input(archive_path)
    packet, audit = prepare(archive)
    work.mkdir(parents=True, exist_ok=False)
    prepared = work / 'prepared.txt'
    prepared.write_text(packet, encoding='ascii', newline='\n')
    original_region = work / 'original-region.si'
    demand_region = work / 'demand-region.si'
    command = [bridge, prepared, original_region, demand_region]
    result = subprocess.run(command, capture_output=True, text=True, timeout=20)
    (work / 'bridge.log').write_text(result.stdout + result.stderr, encoding='utf-8')
    print(result.stdout, end='')
    require(result.returncode == 0, f'C++ bridge failed: {result.stderr}')
    observed = []
    pack_value = None
    for line in result.stdout.splitlines():
        if line.startswith('PACK '):
            line, pack_value = line.rsplit(' ', 1)
        if line.startswith(('REPLAY ', 'DELAY ', 'BUS ', 'PACK ', 'EMPTY ', 'OUTPUT ')):
            observed.append(line)
    require(observed == audit, f'graph action audit differs: {observed} != {audit}')
    print('PASS replay, delay, bus diagnostic, empty and output action order matches archive')
    require(pack_value is not None, 'missing emitted pack')
    original = original_region.read_bytes()
    demand = demand_region.read_bytes()
    check_pack_region(original, demand, pack_value.encode('ascii'))
    check_board_label(bridge, work, packet, original, demand)
    check_bad_packet(bridge, work, packet.replace('prepared_run 1\n', 'prepared_run 0\n', 1),
                     'unsupported PreparedRequest format version')
    missing_readers = packet.replace(f'ports {len(archive.ports)}\n',
                                     f'ports {len(archive.ports) - 1}\n', 1)
    (reader,) = [p for p in archive.ports if p['net'] == PACK_NET and p['direction'] == 'in']
    missing_readers = missing_readers.replace(
        f'{reader["node"]} in {reader["pin"]} {PACK_NET} {reader["bits"]}\n', '', 1,
    )
    check_bad_packet(bridge, work, missing_readers,
                     f'unsupported port arity at record {reader["node"]}')
    for arm, region in [('original', original), ('demand', demand)]:
        candidate = work / f'{arm}.si'
        candidate.write_bytes(archive.source[:archive.start] + region + archive.source[archive.stop:])
        print(f'CHECK CANDIDATE {arm} {candidate}', flush=True)
        check_archive(archive_path, work / f'{arm}-o2', candidate, 'simplexc')
        print(f'PASS {arm} preserved every byte outside the run region')
    for arm in ('original', 'demand'):
        path = work / f'{arm}-o2' / 'candidate.bin'
        print(f'PLAIN O2 {arm} sha256={hashlib.sha256(path.read_bytes()).hexdigest()} path={path}')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--bridge', type=Path, required=True)
    args = parser.parse_args()
    try:
        check_bridge(args.archive.resolve(), args.work.resolve(), args.bridge.resolve())
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as exc:
        print(f'FAIL Counter bridge: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
