#!python3
"""Check RV32IM's shared empty actions and parent-owned bus tails offline."""

import argparse
from collections import Counter, defaultdict
import ctypes
from dataclasses import replace
from functools import reduce
from operator import or_
from pathlib import Path
import random
import struct
import subprocess
import sys

from check_run_families import (
    BASE, CLI_SHA256, FLAGS, LEGACY_FAMILIES, LLVM_SHA256, PAGE_SIZE, invoke, observed_order,
    reference_body, require, sha,
)
from services.si_archive import component, export_run_archive
from services.si_port_bindings import _phase, classify_shared_actions


TAILS = [(16, 1, 2880), (16, 2, 2730), (16, 3, 1726), (14, 0, 1648)]
ALIAS_WRITER = 198
ALIAS_READER = 212
HALT_OFFSET = PAGE_SIZE - 8
SHARED_COUNTS = {0: 1, 51: 1, 78: 41, 84: 44, 85: 6}
PROBE_KINDS = {51, 84, 85}


def tail_statements(net):
    return [f'if vid{net} > and_field_id{net} {{', 'halt()', '}',
            f'let zid{net} = vid{net} >= and_field_id{net}']


def check_roles(rows, bodies):
    counts = Counter(row.role for row in rows)
    require(len(rows) == sum(SHARED_COUNTS.values()),
            f'unexpected classification count {len(rows)}')
    require(not counts['unknown'], f'unknown actions: {counts["unknown"]}; see actions.tsv')
    for row in rows:
        aliases = sorted((bus.owner.pin, bus.owner.net) for bus in row.buses
                         if bus.owner.record_index == row.record_index)
        expected = [line for _, net in aliases for line in tail_statements(net)]
        require(bodies[row.record_index] == expected,
                f'#{row.record_index}: native classification disagrees with archived SI')
    print(f'PASS {len(rows)} native actions matched independent SI: {dict(counts)}', flush=True)


def packet(archive, order, rows, buses, ports, external, *, omit_tail=None):
    indices = {row.record_index for row in rows} | {ALIAS_WRITER, ALIAS_READER}
    indices.update(p.record_index for bus in buses for p in bus.contributors)
    parents = [row for row in rows if archive.records[row.record_index][0] == 78]
    identity = (archive.exe_sha256, archive.board, archive.session_id, archive.pid,
                archive.request_index, archive.source_sha256)
    records = [action.index for action in order if action.index in indices]
    selected_ports = [p for index in records for p in ports[index]]
    lines = [('prepared_run', 1), ('identity', *identity), ('observed_region',),
             ('records', len(records))]
    lines.extend((index, *component(archive.records[index])) for index in records)
    lines.append(('ports', len(selected_ports)))
    lines.extend((p.record_index, p.direction, p.pin, p.net, p.bits) for p in selected_ports)
    lines.extend([('slots', 0), ('actions', len(records))])
    lines.extend((index, 'early') for index in records)
    lines.append(('external_input_nets', len(external)))
    lines.extend((net,) for net in external)
    lines.append(('parent_actions', len(parents)))
    for row in parents:
        lines.extend([(row.record_index, row.permanent_id), ('aliases', len(row.aliases))])
        owned = {bus.owner.pin for bus in row.buses if bus.owner.record_index == row.record_index}
        lines.extend((a.port.pin, a.port.net, int(a.port.pin in row.tagged_alias_pins),
                      int(a.port.pin in owned)) for a in row.aliases)
    emitted_buses = [bus for bus in buses if bus.owner.net != omit_tail]
    lines.append(('shared_buses', len(emitted_buses)))
    for bus in emitted_buses:
        tail = bus.owner
        lines.extend([(tail.net, tail.record_index, tail.pin),
                      ('contributors', len(bus.contributors)),
                      tuple(p.record_index for p in bus.contributors)])
    lines.extend([('output_boundaries', 1), (ALIAS_READER, 0), ('end',)])
    return records, ''.join(' '.join(map(str, row)) + '\n' for row in lines)


def input_pins(ports, record):
    return sorted((p for p in ports[record] if p.direction == 'in'), key=lambda p: p.pin)


def external_nets(ports, buses):
    external = {}
    drivers = {p.record_index for bus in buses for p in bus.contributors}
    for index in [*sorted(drivers), ALIAS_WRITER]:
        for port in input_pins(ports, index):
            require(external.setdefault(port.net, port.bits) == port.bits,
                    f'net {port.net}: conflicting fixture input widths')
    return dict(sorted(external.items()))


def make_program(external, region, outputs, prefix):
    inputs = [f'let {prefix}{net} = load(<U{bits}>, #TEST_BASE + {8 * i})'
              for i, (net, bits) in enumerate(external.items())]
    stores = [f'store(#TEST_BASE + {8 * (len(inputs) + i)}, U64 ({value}))'
              for i, value in enumerate(outputs)]
    return '\n'.join([f'const #TEST_BASE = Ptr {BASE:#x}', 'def halt() None {',
                      f'    let count = load(<U64>, #TEST_BASE + {HALT_OFFSET})',
                      f'    store(#TEST_BASE + {HALT_OFFSET}, count + 1)', '}',
                      'run_sim: while true {', *inputs, *region, *stores, 'break', '}', ''])


def vectors(external, buses, ports):
    generator = random.Random(20261201)
    yield 'all_off', dict.fromkeys(external, 0)
    yield 'same_high', {net: (1 << bits) - 1 for net, bits in external.items()}
    for bus in buses:
        for driver in bus.contributors:
            enable, value = input_pins(ports, driver.record_index)
            inputs = dict.fromkeys(external, 0)
            inputs[enable.net] = 1
            inputs[value.net] = (1 << value.bits) - 1
            yield f'one_{driver.record_index}', inputs
    for i in range(64):
        yield f'pattern_{i}', {net: generator.getrandbits(bits) for net, bits in external.items()}


def expected(inputs, buses, ports, *, omit_diagnostic=None):
    outputs = []
    halt_count = 0
    for bus in buses:
        enabled = []
        for driver in bus.contributors:
            enable, value = input_pins(ports, driver.record_index)
            if inputs[enable.net]:
                enabled.append(inputs[value.net])
        outputs.extend([reduce(or_, enabled, 0), int(bool(enabled))])
        halt_count += int(len(set(enabled)) > 1 and bus.owner.net != omit_diagnostic)
    lhs, rhs = input_pins(ports, ALIAS_WRITER)
    return outputs + [inputs[lhs.net] | inputs[rhs.net]], halt_count


def check_o2(work, cli, name, source, external, buses, ports, *, omit_diagnostic=None):
    si, obj, dll = (work / f'{name}.{ext}' for ext in ('si', 'obj', 'dll'))
    si.write_text(source, encoding='ascii', newline='\n')
    subprocess.run([cli, '--src', si, '--obj-out', obj, '--timing'], check=True, timeout=30)
    subprocess.run(['g++', *FLAGS, '-shared', '-Wl,--export-all-symbols',
                    work / 'host.cc', obj, '-o', dll], check=True, timeout=30)
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.VirtualAlloc.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong)
    kernel.VirtualAlloc.restype = ctypes.c_void_p
    kernel.VirtualFree.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong)
    kernel.VirtualFree.restype = ctypes.c_int
    tick = ctypes.CDLL(str(dll)).tc_main
    tick.argtypes = ()
    tick.restype = None
    require(8 * (len(external) + 2 * len(buses) + 1) <= HALT_OFFSET, 'fixture output overlaps halt count')
    address = kernel.VirtualAlloc(BASE, PAGE_SIZE, 0x3000, 0x04)
    try:
        require(address == BASE, f'cannot allocate fixture page: Win32 {ctypes.get_last_error()}')
        distinguished = 0
        count = 0
        for name_vector, values in vectors(external, buses, ports):
            page = bytearray([0xa5] * PAGE_SIZE)
            struct.pack_into(f'<{len(values)}Q', page, 0, *values.values())
            struct.pack_into('<Q', page, HALT_OFFSET, 0)
            ctypes.memmove(address, bytes(page), PAGE_SIZE)
            tick()
            actual = ctypes.string_at(address, PAGE_SIZE)
            outputs, halts = expected(values, buses, ports, omit_diagnostic=omit_diagnostic)
            _, expected_halts = expected(values, buses, ports)
            struct.pack_into(f'<{len(outputs)}Q', page, 8 * len(values), *outputs)
            struct.pack_into('<Q', page, HALT_OFFSET, halts)
            require(actual == page, f'{name}/{name_vector}: whole-page mismatch, expected halt count {halts}')
            distinguished += int(halts != expected_halts)
            count += 1
        if omit_diagnostic is not None:
            can_conflict = omit_diagnostic in {2880, 2730}
            require((distinguished > 0) == can_conflict,
                    f'{name}: wrong diagnostic sensitivity for the native wiring')
        print(f'PASS {name}: {count} whole pages, changed halt count in {distinguished}', flush=True)
    finally:
        if address:
            require(kernel.VirtualFree(address, 0, 0x8000), 'cannot release offline fixture page')


def execute(root, cli, work):
    work.mkdir(parents=True, exist_ok=False)
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 tool digest mismatch')
    archive = export_run_archive(root, board='rv32im', request_index=2)
    order = observed_order(archive, LEGACY_FAMILIES)
    native_archive = replace(archive, source=b'')
    rows = classify_shared_actions(root, native_archive, tuple(a.index for a in order),
                                   late=frozenset(a.index for a in order if a.phase == 'late'))
    table = ['record\tkind\trole\talias_nets\ttail_nets\treason']
    for row in rows:
        aliases = ','.join(str(alias.port.net) for alias in row.aliases)
        tails = ','.join(str(bus.owner.net) for bus in row.buses
                         if bus.owner.record_index == row.record_index)
        table.append(f'{row.record_index}\t{archive.records[row.record_index][0]}\t{row.role}\t'
                     f'{aliases}\t{tails}\t{row.diagnostic}')
        if row.diagnostic:
            print(f'UNKNOWN #{row.record_index}: {row.diagnostic}', flush=True)
    (work / 'actions.tsv').write_text('\n'.join(table) + '\n', encoding='utf-8')
    coverage = Counter(archive.records[row.record_index][0] for row in rows)
    require(coverage == SHARED_COUNTS, f'changed fixed cohort {coverage}')
    bodies = reference_body(archive, order)
    check_roles(rows, bodies)
    refresh = _phase(archive, 'refresh')
    populated = {statement.action.record_index for statement in refresh.statements}
    probes = {row.record_index for row in rows if archive.records[row.record_index][0] in PROBE_KINDS}
    require(not probes.intersection(populated | refresh.late),
            'native probe classification disagrees with archived refresh')
    shifted = classify_shared_actions(root, native_archive, tuple(a.index for a in order),
                                      late=frozenset({16, 65, 78}))
    bad = {row.record_index for row in shifted if row.role == 'unknown' and row.diagnostic}
    require({16, 65, 78} <= bad, 'late parent or probe failed to produce an unknown result')
    buses = tuple(bus for row in rows for bus in row.buses if bus.owner.record_index == row.record_index)
    require([(b.owner.record_index, b.owner.pin, b.owner.net) for b in buses] == TAILS,
            'unexpected parent-owned tails')
    ports = defaultdict(list)
    for port in archive.ports:
        ports[port.record_index].append(port)
    external = external_nets(ports, buses)
    driver = work / 'run_shared_actions_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_shared_actions_test.cc', '-o', driver], check=True, timeout=90)
    indices, text = packet(native_archive, order, rows, buses, ports, external)
    result = invoke(driver, work / 'combined.prepared', text)
    require(result.returncode == 0, result.stderr.strip())
    lines = result.stdout.splitlines()
    outputs = []
    for line, (owner, _, net) in zip(lines, TAILS):
        tag, wire, record, value, valid = line.split()
        require((tag, int(wire), int(record)) == ('BUS', net, owner), f'wrong tail mapping {line}')
        outputs.extend((f'runv{value}', f'runv{valid}'))
    tag, record, value = lines[len(TAILS)].split()
    require((tag, int(record)) == ('OUT', ALIAS_READER), 'missing direct alias consumer result')
    outputs.append(f'runv{value}')
    print('PASS omitted diagnostics rejected by graph validator on all four tails')
    candidate = lines[len(TAILS) + 1:]
    _, removed = packet(native_archive, order, rows, buses, ports, external, omit_tail=2880)
    failed = invoke(driver, work / 'missing-parent-tail.prepared', removed)
    require(failed.returncode != 0 and not failed.stdout and 'missing parent bus tail binding' in failed.stderr,
            f'missing parent tail binding was not refused: {failed.stderr}')
    print(f'PASS rejected missing parent bus binding: {failed.stderr.strip()}')

    (work / 'host.cc').write_text('extern "C" void thread_exit() {}\n', encoding='ascii')
    reference_outputs = [expr for bus in buses for expr in (f'vid{bus.owner.net}', f'zid{bus.owner.net}')]
    reference_output, = (p for p in ports[ALIAS_READER] if p.direction == 'out')
    reference_outputs.append(f'vid{reference_output.net}')
    reference = [line for index in indices for line in bodies[index]]
    check_o2(work, cli, 'candidate', make_program(external, candidate, outputs, 'runin'), external, buses, ports)
    check_o2(work, cli, 'reference', make_program(external, reference, reference_outputs, 'vid'), external, buses, ports)
    for bus in buses:
        net = bus.owner.net
        start = reference.index(tail_statements(net)[0])
        require(reference[start:start + 4] == tail_statements(net), f'missing diagnostic for {net}')
        mutant = reference[:start] + reference[start + 3:]
        source = make_program(external, mutant, reference_outputs, 'vid')
        check_o2(work, cli, f'no-diagnostic-{net}', source, external, buses, ports, omit_diagnostic=net)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('archive', 'cli', 'work'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    args = parser.parse_args()
    try:
        execute(args.archive.resolve(), args.cli.resolve(), args.work.resolve())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL shared action fixture: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
