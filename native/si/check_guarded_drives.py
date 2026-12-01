#!python3
"""Check the complete archived switch families with the common run emitter."""

import argparse
from collections import Counter, defaultdict
import ctypes
from dataclasses import dataclass, replace
from functools import reduce
from operator import and_, or_
from pathlib import Path
import random
import re
import struct
import subprocess
import sys

from check_run_families import (
    BASE, CLI_SHA256, FLAGS, LEGACY_FAMILIES, LLVM_SHA256, PAGE_SIZE, compile_fixture, fixture_page, fixture_tick,
    invoke, observed_order, reference_body, require, sha,
)
from check_shared_actions import tail_statements
from services.si_archive import RunArchive, RunPort, component, export_run_archive
from services.si_port_bindings import GuardedDriveEvidence, SharedBusEvidence, bind_guarded_drives


ARCHIVES = {'counter': (4, {12: 27}, 6), 'rv32im': (2, {12: 33, 25: 23, 54: 2}, 25)}
BUFFER_RECORDS = {208: 2880, 290: 2154}
TRACE_COUNT = 2032
TRACE_START = TRACE_COUNT + 8
TRACE_FIELDS = 4


@dataclass(frozen=True)
class Projection:
    archive: RunArchive
    actions: tuple[int, ...]
    drives: dict[int, GuardedDriveEvidence]
    buses: dict[int, SharedBusEvidence]
    buffers: dict[int, tuple[RunPort, RunPort]]
    external: dict[int, int]
    projected_offsets: dict[int, int]
    early: dict[int, list[RunPort]]

    def result_start(self):
        return 8 * (len(self.external) + len(self.projected_offsets))

    def buffer_offset(self, index):
        return self.result_start() + 24 * len(self.buses) + 8 * list(self.buffers).index(index)


def project(root, archive, order):
    require(not archive.source, 'candidate projection must not receive reference SI')
    native = bind_guarded_drives(root, archive, order)
    pos = {index: i for i, index in enumerate(order)}
    drives = {drive.output.record_index: drive for drive in native.drives}
    buses = dict(sorted(((bus.owner.net, bus) for bus in native.buses),
                        key=lambda pair: (pos[pair[1].owner.record_index], pair[1].owner.pin)))
    buffers = {}
    if archive.board == 'rv32im':
        for index, net in BUFFER_RECORDS.items():
            ports = [port for port in archive.ports if port.record_index == index]
            require(len(ports) == 2 and archive.records[index][0] == 80, 'wrong buffer record')
            source, output = ports
            require(source == RunPort(index, 'in', 0, net, 32)
                    and output.direction == 'out' and output.pin == 0 and output.bits == 32,
                    'unexpected buffer pins')
            buffers[index] = (source, output)
    selected = {*drives, *buffers, *(bus.owner.record_index for bus in buses.values())}
    inputs = [port for drive in drives.values() for port in (drive.enable, drive.data) if port]
    inputs += [source for source, _ in buffers.values()]
    external = {}
    early = defaultdict(list)
    for port in inputs:
        bus = buses.get(port.net)
        if bus is None:
            require(external.setdefault(port.net, port.bits) == port.bits, 'inconsistent boundary width')
            continue
        require(pos[bus.contributors[-1].record_index] < pos[port.record_index]
                and bus.owner.bits == port.bits, f'#{port.record_index}: input before bus value publication')
        if pos[port.record_index] < pos[bus.owner.record_index]:
            early[port.net].append(port)
    projected = {index: 8 * (len(external) + offset) for offset, index in enumerate(
        index for index, drive in drives.items() if drive.cache_offset is not None)}
    return Projection(archive, tuple(index for index in order if index in selected),
                      drives, buses, buffers, dict(sorted(external.items())), projected, early)


def packet(projection):
    p = projection
    archive = p.archive
    identity = (archive.exe_sha256, archive.board, archive.session_id, archive.pid,
                archive.request_index, archive.source_sha256)
    ports = [port for drive in p.drives.values() for port in (drive.enable, drive.data, drive.output)
             if port is not None]
    ports.extend(port for pair in p.buffers.values() for port in pair)
    parents = defaultdict(list)
    for bus in p.buses.values():
        owner = bus.owner
        if owner.record_index not in p.drives:
            parents[owner.record_index].append(owner)
            ports.append(owner)
    rows = [('prepared_run', 1), ('identity', *identity), ('observed_region',),
            ('records', len(p.actions))]
    rows.extend((index, *component(archive.records[index])) for index in p.actions)
    rows.append(('ports', len(ports)))
    rows.extend((port.record_index, port.direction, port.pin, port.net, port.bits) for port in ports)
    rows.extend([('slots', 0), ('actions', len(p.actions))])
    rows.extend((index, 'early') for index in p.actions)
    rows.extend([('external_input_nets', len(p.external)), tuple(p.external),
                 ('parent_actions', len(parents))])
    for index, aliases in parents.items():
        rows.extend([(index, component(archive.records[index])[1]), ('aliases', len(aliases))])
        rows.extend((port.pin, port.net) for port in aliases)
    rows.append(('shared_buses', len(p.buses)))
    for net, bus in p.buses.items():
        readers = p.early.get(net, ())
        rows.extend([(net, bus.owner.record_index, bus.owner.pin),
                     ('contributors', len(bus.contributors)),
                     tuple(port.record_index for port in bus.contributors),
                     ('early_value_readers', len(readers))])
        rows.extend((port.record_index, port.pin) for port in readers)
    rows.append(('projected_guarded_drives', len(p.projected_offsets)))
    rows.extend((index, component(archive.records[index])[1], offset, p.drives[index].cache_offset)
                for index, offset in p.projected_offsets.items())
    rows.extend([('buffer_outputs', len(p.buffers)), tuple(p.buffers), ('end',)])
    return ''.join(' '.join(map(str, row)) + '\n' for row in rows)


def trace_line(line, net):
    require(line.strip() == 'halt()', 'unexpected halt statement')
    return line.replace('halt()', f'halt(U32 {net})')


def candidate(projection, bridge, work):
    p = projection
    result = invoke(bridge, work / 'candidate.prepared', packet(p))
    require(result.returncode == 0, result.stderr.strip())
    header, region = result.stdout.split('\nSI\n', 1)
    outputs = []
    buffers = {}
    for row in header.splitlines():
        tag, *fields = row.split()
        if tag == 'BUS':
            outputs.append((int(fields[0]), tuple(f'runv{id_}' for id_ in fields[1:])))
        else:
            require(tag == 'BUFFER' and len(fields) == 2, f'invalid bridge result {row}')
            buffers[f'runv{fields[1]}'] = p.buffer_offset(int(fields[0]))
    require([net for net, _ in outputs] == list(p.buses), 'wrong candidate tail order')
    require(len(buffers) == len(p.buffers), 'missing candidate buffer values')
    body = []
    tails = iter(p.buses)
    for line in region.splitlines():
        body.append(trace_line(line, next(tails)) if line.strip() == 'halt()' else line)
        if match := re.match(r'\s*let (runv\d+) = ', line):
            offset = buffers.pop(match[1], None)
            if offset is not None:
                body.append(f'store(#TEST_BASE + {offset}, U64 {match[1]})')
    require(next(tails, None) is None and not buffers, 'candidate observations could not be inserted')
    return body, [value for _, values in outputs for value in values]


def reference(projection, archive, order):
    p = projection
    bodies = reference_body(archive, order)
    body = []
    tails = defaultdict(list)
    for net, bus in p.buses.items():
        tails[bus.owner.record_index].append(net)
    for index in p.actions:
        lines = bodies[index]
        if index in p.drives:
            drive = p.drives[index]
            net, bits = drive.output.net, drive.output.bits
            guard = f'if (U1 vid{drive.enable.net}) != 0 {{'
            position = lines.index(guard)
            accumulation = lines[position + 1:position + 3]
            require(len(accumulation) == 2 and accumulation[0].startswith(f'vid{net} |= U{bits} ')
                    and accumulation[1].startswith(f'and_field_id{net} &= U{bits} '),
                    f'#{index}: archived contribution disagrees with native output')
            if drive.data is not None:
                require(all(re.findall(r'vid\d+', line.split('=', 1)[1])
                            == [f'vid{drive.data.net}'] for line in accumulation),
                        f'#{index}: archived data source disagrees with native pin')
                body.extend(lines if not tails[index] else lines[:-4])
            else:
                require(position == 2 and lines[1].startswith(f'let value_{index} = load('),
                        f'#{index}: unknown archived load boundary')
                cache = f'store(#SIMULATION_STATE + {drive.cache_offset}, value_{index}) // Output cache'
                require(lines[position + 4] == cache, f'#{index}: archived cache disagrees with native slot')
                body.append(f'let value_{index} = load(<U32>, #RUN_INPUT + {p.projected_offsets[index]})')
                body.extend(lines[position:position + 5])
        elif index in p.buffers:
            source, output = p.buffers[index]
            require(lines == [f'var vid{output.net} = U32 (U32 vid{source.net})'],
                    f'#{index}: unexpected archived buffer statement')
            body.extend(lines)
            body.append(f'store(#TEST_BASE + {p.buffer_offset(index)}, U64 vid{output.net})')
        previous = -1
        for net in tails[index]:
            tail = tail_statements(net)
            start = lines.index(tail[0])
            require(start > previous and lines[start:start + 4] == tail, f'net {net}: wrong archived tail')
            previous = start
            body.extend([tail[0], trace_line(tail[1], net), *tail[2:]])
    return body, [value for net in p.buses
                  for value in (f'vid{net}', f'and_field_id{net}', f'zid{net}')]


def program(projection, body, outputs, prefix):
    p = projection
    init = [f'let {prefix}{net} = load(<U{bits}>, #TEST_BASE + {8 * i})'
            for i, (net, bits) in enumerate(p.external.items())]
    stores = [f'store(#TEST_BASE + {p.result_start() + 8 * i}, U64 ({value}))'
              for i, value in enumerate(outputs)]
    trace = [f'load(<U64>, #TEST_BASE + {p.buffer_offset(208)})' if 208 in p.buffers else 'U64 0']
    trace += [f'U64 load(<U32>, #SIMULATION_STATE + {p.drives[index].cache_offset})'
              for index in p.projected_offsets]
    trace.extend(['U64 0'] * (TRACE_FIELDS - 1 - len(trace)))
    locations = [f'let addr = #TEST_BASE + {TRACE_START} + Int (count * {TRACE_FIELDS * 8})',
                 'store(addr, U64 net)']
    locations.extend(f'store(addr + {8 * i}, {value})' for i, value in enumerate(trace, 1))
    return '\n'.join([f'const #TEST_BASE = Ptr {BASE:#x}', 'const #SIMULATION_STATE = #TEST_BASE',
                      'const #RUN_INPUT = #TEST_BASE', 'def halt(net: U32) None {',
                      f'let count = load(<U64>, #TEST_BASE + {TRACE_COUNT})', *locations,
                      f'store(#TEST_BASE + {TRACE_COUNT}, count + 1)', '}',
                      'run_sim: while true {', *init, *body, *stores, 'break', '}', ''])


def vectors(projection):
    p = projection
    shapes = [*p.external.values(), *([32] * len(p.projected_offsets))]
    yield 'zero', [0] * len(shapes)
    yield 'ones', [(1 << width) - 1 for width in shapes]
    for bit in range(max(shapes, default=0)):
        yield f'bit_{bit}', [1 << bit if bit < width else 1 for width in shapes]
    generator = random.Random(20261201)
    for i in range(224):
        yield f'pattern_{i}', [generator.getrandbits(width) for width in shapes]


def expected(projection, values):
    p = projection
    page = bytearray([0xa5] * PAGE_SIZE)
    struct.pack_into(f'<{len(values)}Q', page, 0, *values)
    current = dict(zip(p.external, values[:len(p.external)], strict=True))
    live = defaultdict(list)
    by_owner = defaultdict(list)
    for net, bus in p.buses.items():
        by_owner[bus.owner.record_index].append(net)
    tail_index = {net: i for i, net in enumerate(p.buses)}
    categories = {}
    count = 0
    for index in p.actions:
        if drive := p.drives.get(index):
            if drive.data is None:
                value = values[p.projected_offsets[index] // 8]
                struct.pack_into('<I', page, drive.cache_offset, value)
            else:
                value = current[drive.data.net] & ((1 << drive.output.bits) - 1)
            net = drive.output.net
            if current[drive.enable.net]:
                live[net].append(value)
            if index == p.buses[net].contributors[-1].record_index:
                current[net] = reduce(or_, live[net], 0)
        if index in p.buffers:
            source, _ = p.buffers[index]
            struct.pack_into('<Q', page, p.buffer_offset(index), current[source.net])
        for net in by_owner[index]:
            intersection = reduce(and_, live[net], (1 << p.buses[net].owner.bits) - 1)
            distinct = len(set(live[net]))
            categories[net] = (len(live[net]) > 1, distinct)
            struct.pack_into('<3Q', page, p.result_start() + 24 * tail_index[net],
                             current[net], intersection, bool(live[net]))
            if distinct > 1:
                report = [struct.unpack_from('<Q', page, p.buffer_offset(208))[0]
                          if 208 in p.buffers else 0]
                report.extend(struct.unpack_from('<I', page, p.drives[r].cache_offset)[0]
                              for r in p.projected_offsets)
                report.extend([0] * (TRACE_FIELDS - 1 - len(report)))
                struct.pack_into(f'<{TRACE_FIELDS}Q', page,
                                 TRACE_START + count * TRACE_FIELDS * 8, net, *report)
                count += 1
    struct.pack_into('<Q', page, TRACE_COUNT, count)
    return page, categories


def check_o2(work, cli, name, source, projection):
    tick = fixture_tick(compile_fixture(work, cli, name, source))
    categories = defaultdict(set)
    with fixture_page(PAGE_SIZE) as address:
        count = 0
        for label, values in vectors(projection):
            initial = bytearray([0xa5] * PAGE_SIZE)
            struct.pack_into(f'<{len(values)}Q', initial, 0, *values)
            struct.pack_into('<Q', initial, TRACE_COUNT, 0)
            ctypes.memmove(address, bytes(initial), PAGE_SIZE)
            tick()
            actual = ctypes.string_at(address, PAGE_SIZE)
            want, seen = expected(projection, values)
            if want != actual:
                differing = next(i for i, (a, b) in enumerate(zip(want, actual)) if a != b)
                raise ValueError(f'{name}/{label}: page mismatch at {differing:#x}: '
                                 f'{actual[differing]:#x} != {want[differing]:#x}')
            for net, category in seen.items():
                categories[net].add(category)
            count += 1
    focus_nets = (295,) if projection.archive.board == 'counter' else (2154, 2880)
    for net in focus_nets:
        expect = {(False, 0), (False, 1), (True, 1)}
        if net != 295:
            require(any(distinct > 1 for _, distinct in categories[net]), f'net {net}: missing conflict')
        require(expect <= categories[net], f'net {net}: missing drive cases {expect - categories[net]}')
    print(f'PASS {name}: {count} whole pages; focus states '
          f'{[(net, sorted(categories[net])) for net in focus_nets]}', flush=True)


def check_negatives(projection, bridge, work):
    if projection.archive.board != 'rv32im':
        return
    p = projection
    no_early = dict(p.early)
    no_early.pop(2880)
    mixed = p.buses[2154]
    missing_driver = dict(p.buses)
    missing_driver[2154] = replace(mixed, contributors=mixed.contributors[:-1])
    swapped = dict(p.buses)
    first, second, *others = mixed.contributors
    swapped[2154] = replace(mixed, contributors=(second, first, *others))
    too_early = list(p.actions)
    too_early.remove(208)
    too_early.insert(too_early.index(p.buses[2880].contributors[-1].record_index), 208)
    for name, bad, diagnostic in (
            ('missing-value-read', replace(p, early=no_early), 'unbound net value read'),
            ('unfinished-value-read', replace(p, actions=tuple(too_early)), 'net read before final driver'),
            ('missing-drive', replace(p, buses=missing_driver), 'contributor set mismatch'),
            ('reordered-drive', replace(p, buses=swapped), 'contributor order mismatch')):
        result = invoke(bridge, work / f'{name}.prepared', packet(bad))
        require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
                f'{name}: wrong outcome {result.stderr}')
        print(f'PASS rejected {name}: {result.stderr.strip()}', flush=True)


def execute(args):
    args.work.mkdir(parents=True, exist_ok=False)
    for tool, digest in ((args.cli, CLI_SHA256), (args.cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 tool digest mismatch')
    bridge = args.work / 'run_guarded_drive_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_guarded_drive_test.cc', '-o', bridge], check=True, timeout=90)
    for board, root in (('counter', args.counter), ('rv32im', args.rv32im)):
        work = args.work / board
        work.mkdir()
        request_index, expected_kinds, expected_buses = ARCHIVES[board]
        archive = export_run_archive(root, board=board, request_index=request_index)
        order = observed_order(archive, LEGACY_FAMILIES)
        p = project(root, replace(archive, source=b''), tuple(action.index for action in order))
        kinds = Counter(archive.records[index][0] for index in p.drives)
        require(kinds == expected_kinds and len(p.buses) == expected_buses,
                f'{board}: unexpected cohort {kinds}, {len(p.buses)} buses')
        require(p.result_start() + 24 * len(p.buses) + 8 * len(p.buffers) <= TRACE_COUNT
                and TRACE_START + TRACE_FIELDS * 8 * len(p.buses)
                <= min((p.drives[i].cache_offset for i in p.projected_offsets), default=PAGE_SIZE),
                'fixture data overlaps trace or cache')
        print(f'PASS {board} request {request_index}: {dict(kinds)}, {len(p.buses)} buses', flush=True)
        check_negatives(p, bridge, work)
        for name, (body, outputs), prefix in (
                ('candidate', candidate(p, bridge, work), 'runin'),
                ('reference', reference(p, archive, order), 'vid')):
            check_o2(work, args.cli, name, program(p, body, outputs, prefix), p)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('counter', 'rv32im', 'cli', 'work'):
        parser.add_argument(f'--{name}', type=lambda value: Path(value).resolve(), required=True)
    try:
        execute(parser.parse_args())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL guarded drive fixtures: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
