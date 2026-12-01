#!python3
"""Run the four RV32IM request 2 state pairs against independent archived SI at O2."""

import argparse
from collections import Counter
from dataclasses import dataclass, replace
import ctypes
from pathlib import Path
import re
import struct
import subprocess
import sys

from check_run_families import (
    BASE, CLI_SHA256, FLAGS, LEGACY_FAMILIES, LLVM_SHA256, PAGE_SIZE, compile_fixture, fixture_page, fixture_tick,
    invoke, observed_order, ports_by, reference_body, require,
)
from services.si_archive import RunPort, component, export_run_archive, sha
from services.si_port_bindings import STATE_PAIR_NAMES, PortBindings, RequestIdentity, ValueDriver


EXPECTED_PAIRS = {216: 691, 211: 690, 64: 689, 50: 688}
MUX = 214
BIT_READER = 217
BIT_READER_NET = 920
AND_READER = 219
HALT_BEFORE = 689
STOP_INPUT = 56
REFRESH_COMMAND = 64
STOPPED = 72
TICKS = 80
OUTPUTS = 96
STOP_WITNESS = 160


@dataclass(frozen=True)
class Pair:
    early: int
    late: int
    kind: int
    state: int
    cache: int
    output: RunPort
    inputs: tuple[RunPort, ...]
    reader_versions: str


def verified_selection(archive, resolver):
    order = observed_order(archive, LEGACY_FAMILIES)
    refresh_archive = replace(archive, run_span=archive.refresh_span)
    refresh_order = observed_order(refresh_archive, LEGACY_FAMILIES)
    run = reference_body(archive, order)
    refresh = reference_body(refresh_archive, refresh_order)
    by_record = ports_by(archive, 'record_index')
    request = RequestIdentity.from_archive(archive)
    records = {action.index: (*component(archive.records[action.index]), action.phase)
               for action in order if component(archive.records[action.index])[0] in STATE_PAIR_NAMES}
    require(Counter((kind, phase) for kind, _, phase in records.values()) == {
        (kind, phase): count for kind, count in ((13, 1), (39, 1), (55, 2))
        for phase in ('early', 'late')}, 'unexpected state family enumeration')
    peers = {(kind, permanent_id): record for record, (kind, permanent_id, _) in records.items()}
    require(len(peers) == len(records), 'nonunique state pair identity')
    pairs = []
    for early, (kind, permanent_id, phase) in records.items():
        if phase == 'late':
            continue
        late = peers.get((kind, -permanent_id))
        require(permanent_id > 0 and late == EXPECTED_PAIRS.get(early)
                and records[late][2] == 'late', f'#{early}: wrong late pair identity')
        output, = by_record[early]
        inputs = tuple(sorted(by_record[late], key=lambda port: port.pin))
        bits = 1 if kind == 13 else 32
        require(output.direction == 'out' and output.pin == 0 and output.bits == bits,
                f'#{early}: unsupported state output')
        require([(port.direction, port.pin, port.bits) for port in inputs] == (
            [('in', 0, 1), ('in', 1, bits)] if kind == 39 else [('in', 0, bits)]),
            f'#{late}: unsupported state input')
        state = struct.unpack_from('<Q', archive.records[early], 0x58)[0]
        cache = struct.unpack_from('<Q', archive.records[early], 0x70)[0]
        net = resolver.net(output.net, identity=request)
        driver, = net.drivers
        require(isinstance(driver, ValueDriver) and driver.port == output and driver.cache is not None
                and driver.cache.slot == cache, f'#{early}: output/cache evidence mismatch')
        early_value = f'value_{early}'
        require(run[early] == [
            f'let {early_value} = load(<U{bits}>, #SIMULATION_STATE + {state})',
            f'store(#SIMULATION_STATE + {cache}, {early_value}) // Output cache',
            f'var vid{output.net} = U{bits} {early_value}',
        ], f'#{early}: early read/cache/publication body disagrees with evidence')
        name = f'value_id{output.net}'
        mirror = output.net + (bits + 7) // 8
        require(refresh[early] == [
            f'let {name} = load(<U{bits}>, #SIMULATION_STATE + {cache})',
            f'store(#SIMULATION_STATE + {output.net}, U{bits} ({name}))',
            f'store(#SIMULATION_STATE + {mirror}, U{bits} ({name}))',
        ] and not refresh[late], f'#{early}/#{late}: unexpected refresh body')
        store = rf'store\(#SIMULATION_STATE \+ {state}, U{bits} \(\(?U{bits} vid{inputs[-1].net}\)?\)\)'
        lines = run[late]
        if kind == 39:
            require(len(lines) == 3 and lines[0] == f'if (U1 vid{inputs[0].net}) == 1 {{'
                    and lines[2] == '}', f'#{late}: wrong enable guard')
            lines = lines[1:2]
        require(len(lines) == 1 and re.fullmatch(store, lines[0]),
                f'#{late}: wrong late commit slot or data net')
        late_action = next(action for action in order if action.index == late)
        run_start_line = archive.source[:archive.run_span[0]].count(b'\n') + 1
        late_line = run_start_line + late_action.line
        if kind == 13:
            reader, = net.boundary.readers
            use, = reader.run_value_reads
            require(use.record_index == BIT_READER and driver.run_definition.line < late_line < use.line,
                    f'#{early}: missing read of published value after late commit')
        uses = ','.join(f'#{use.record_index}:{use.line}' for reader in net.boundary.readers
                        for use in reader.run_value_reads)
        passive = ','.join(f'#{reader.port.record_index}:{reader.role}'
                           for reader in net.boundary.passive_inputs)
        readers = f'L{driver.run_definition.line}->{uses or "none"};passive={passive or "none"}'
        pairs.append(Pair(early, late, kind, state, cache, output, inputs, readers))
    require({pair.early: pair.late for pair in pairs} == EXPECTED_PAIRS, 'missing state pair')
    selected = set(records) | {MUX, BIT_READER, AND_READER}
    actions = tuple(action for action in order if action.index in selected)
    ports = tuple(port for port in archive.ports if port.record_index in selected)
    external = {}
    for port in ports:
        if port.direction != 'in':
            continue
        net = resolver.net(port.net, identity=request)
        require(len(net.drivers) == 1 and isinstance(net.drivers[0], ValueDriver)
                and net.settlement is None, f'net {port.net}: expected one value version')
        require(sum(port in reader.ports and bool(reader.run_value_reads)
                    for reader in net.boundary.readers) == 1,
                f'#{port.record_index}:{port.pin}: missing observed read')
        if net.drivers[0].port.record_index not in selected:
            external[port.net] = port.bits
    return tuple(pairs), actions, ports, dict(sorted(external.items())), run, refresh


def packet(archive, pairs, actions, ports, external, *, extended=True, observe_halt=False):
    rows = [('prepared_run', 2), ('identity', archive.exe_sha256, archive.board, archive.session_id,
                                archive.pid, archive.request_index, archive.source_sha256),
            ('observed_region',), ('records', len(actions))]
    rows.extend((action.index, *component(archive.records[action.index])) for action in actions)
    rows.append(('ports', len(ports)))
    rows.extend((p.record_index, p.direction, p.pin, p.net, p.bits) for p in ports)
    rows.append(('slots', 2 * len(pairs)))
    for pos, pair in enumerate(pairs):
        rows.extend(((2 * pos, pair.state, pair.output.bits),
                     (2 * pos + 1, pair.cache, pair.output.bits)))
    rows.append(('actions', len(actions)))
    rows.extend((action.index, action.phase) for action in actions)
    rows.extend((('extended_state_pairs', int(extended)), ('state_pairs', len(pairs))))
    rows.extend((pair.early, pair.late, 2 * pos, 2 * pos + 1) for pos, pair in enumerate(pairs))
    rows.append(('external_input_nets', len(external)))
    rows.extend((net,) for net in external)
    rows.append(('output_boundaries', len(pairs)))
    rows.extend((pair.early, pair.output.pin, 1, 1) for pair in pairs)
    rows.append(('bit_reader', BIT_READER))
    rows.append(('observe_halt', 1, HALT_BEFORE, STOP_INPUT) if observe_halt else ('observe_halt', 0))
    rows.append(('end',))
    return ''.join(' '.join(map(str, row)) + '\n' for row in rows)


def candidate_body(driver, work, text, pairs, name):
    result = invoke(driver, work / f'{name}.prepared', text)
    require(result.returncode == 0, result.stderr.strip())
    lines = result.stdout.splitlines()
    published = []
    for pair, line in zip(pairs, lines[:len(pairs)], strict=True):
        match = re.fullmatch(rf'RESULT {pair.early} (\d+)', line)
        require(match, f'#{pair.early}: missing audited value id')
        published.append(f'runv{match[1]}')
    bit = re.fullmatch(r'BIT_RESULT (\d+)', lines[len(pairs)])
    require(bit, 'missing audited bit reader id')
    return lines[len(pairs) + 1:], published, f'runv{bit[1]}'


def load(bits, slot):
    return f'load(<U{bits}>, #SIMULATION_STATE + {slot})'


def store(slot, expression):
    return f'store(#SIMULATION_STATE + {slot}, {expression})'


def program(pairs, external, region, published, bit, refresh, prefix, observe_halt):
    lines = [f'const #SIMULATION_STATE = Ptr {BASE:#x}',
             f'const #RUN_INPUT = Ptr {BASE:#x}', 'def mode_refresh() None {']
    lines.extend(line for pair in pairs for line in refresh[pair.early])
    lines.append('}')
    if observe_halt:
        lines.extend(['def halt() None {', store(STOPPED, 'U1 1')])
        for pos, pair in enumerate(pairs):
            bits = pair.output.bits
            lines.append(store(STOP_WITNESS + 16 * pos, f'U64 ({load(bits, pair.state)})'))
            lines.append(store(STOP_WITNESS + 16 * pos + 8, f'U64 ({load(bits, pair.cache)})'))
        lines.append('}')
    lines.extend(['run_sim: while true {', f'if {load(1, REFRESH_COMMAND)} != 0 {{',
                  'mode_refresh()', f'}} elif {load(1, STOPPED)} == 0 {{'])
    lines.extend(f'let {prefix}{net} = {load(bits, 8 * pos)}'
                 for pos, (net, bits) in enumerate(external.items()))
    lines.extend(region)
    for pos, value in enumerate(published):
        lines.append(store(OUTPUTS + 8 * pos, f'U64 ({value})'))
    lines.append(store(OUTPUTS + 8 * len(pairs), f'U64 ({bit})'))
    lines.extend([store(TICKS, f'{load(64, TICKS)} + 1'), '}', 'break', '}', ''])
    return '\n'.join(lines)


def write(page, offset, bits, value):
    size = (bits + 7) // 8
    page[offset:offset + size] = value.to_bytes(size, 'little')


def actual_page(address):
    return ctypes.string_at(address, PAGE_SIZE)


def check_page(address, expected, name):
    actual = actual_page(address)
    if actual != expected:
        difference = next(i for i, (got, want) in enumerate(zip(actual, expected, strict=True))
                          if got != want)
        raise ValueError(f'{name}: page byte {difference}: {actual[difference]:02x} != '
                         f'{expected[difference]:02x}')


def refresh_page(tick, address, page, pairs, cached, name):
    write(page, REFRESH_COMMAND, 1, 1)
    ctypes.memmove(address, bytes(page), PAGE_SIZE)
    tick()
    for pair, value in zip(pairs, cached, strict=True):
        width = pair.output.bits
        write(page, pair.output.net, width, value)
        write(page, pair.output.net + (width + 7) // 8, width, value)
    check_page(address, page, name)
    write(page, REFRESH_COMMAND, 1, 0)


def exercise(tick, name, pairs, external, *, observe_halt):
    ticks = 0
    refreshes = 0
    stops = 0
    holds = 0
    with fixture_page(PAGE_SIZE) as address:
        for enable_pattern in ((0, 1, 0, 1), (1, 0, 1, 0), (0, 0, 0, 0), (1, 1, 1, 1)):
            for stop_at in ((None, 1, 4) if observe_halt else (None,)):
                page = bytearray([0xa5] * PAGE_SIZE)
                state = [0, 0x80000005, 0x01020304, 0xe5f60718]
                cached = [1, 0xfedcba98, 0x98765432, 0x87654321]
                require([pair.early for pair in pairs] == [216, 211, 64, 50],
                        'fixture needs initial state in observed order')
                for pair, initial, preexisting in zip(pairs, state, cached, strict=True):
                    write(page, pair.state, pair.output.bits, initial)
                    write(page, pair.cache, pair.output.bits, preexisting)
                write(page, STOPPED, 1, 0)
                write(page, TICKS, 64, 0)
                refresh_page(tick, address, page, pairs, cached, f'{name} before first run')
                refreshes += 1
                for index, enabled in enumerate(enable_pattern, start=1):
                    stop = index == stop_at
                    values = {916: int(not state[0]), 1116: int(index != 1), 922: 0x80000000,
                              2145: enabled, 1038: 0x11220000 + index, 2902: 0xfefe0000 + index}
                    require(values.keys() == external.keys(), 'unexpected fixture boundary nets')
                    for pos, net in enumerate(external):
                        write(page, 8 * pos, 64, values[net])
                    write(page, STOP_INPUT, 1, int(stop))
                    ctypes.memmove(address, bytes(page), PAGE_SIZE)
                    tick()
                    old = state.copy()
                    select = values[1116] and not old[0]
                    state = [values[916], values[2902], values[922] if select else old[1],
                             values[1038] if enabled else old[3]]
                    if stop:
                        write(page, STOPPED, 1, 1)
                        before_stop = [state[0], *old[1:]]
                        for pos, (last_state, cache) in enumerate(zip(before_stop, old, strict=True)):
                            write(page, STOP_WITNESS + 16 * pos, 64, last_state)
                            write(page, STOP_WITNESS + 16 * pos + 8, 64, cache)
                        stops += 1
                    for pos, (pair, committed, cache) in enumerate(zip(pairs, state, old, strict=True)):
                        write(page, pair.state, pair.output.bits, committed)
                        write(page, pair.cache, pair.output.bits, cache)
                        write(page, OUTPUTS + 8 * pos, 64, cache)
                    write(page, OUTPUTS + 8 * len(pairs), 64, 1 - old[0])
                    write(page, TICKS, 64, index)
                    check_page(address, page, f'{name} tick {index} enable={enabled} stop={stop}')
                    ticks += 1
                    holds += not enabled
                    refresh_page(tick, address, page, pairs, old, f'{name} refresh after tick {index}')
                    refreshes += 1
                    if stop:
                        ctypes.memmove(address, bytes(page), PAGE_SIZE)
                        tick()
                        check_page(address, page, f'{name} dispatch after stopping')
                        break
    print(f'PASS {name}: {ticks} ticks, {holds} disabled writes, {stops} stop commits, '
          f'{refreshes} refreshes (whole pages)', flush=True)


def write_enumeration(work, archive, pairs):
    rows = ['kind\tearly\tlate\tpermanent_id\twidth\tstate\tcache\toutput\tinputs\trun_reader_versions']
    for pair in pairs:
        inputs = ','.join(f'{port.pin}:{port.net}:U{port.bits}' for port in pair.inputs)
        permanent_id = component(archive.records[pair.early])[1]
        rows.append('\t'.join(map(str, (STATE_PAIR_NAMES[pair.kind], pair.early, pair.late, permanent_id,
                                         pair.output.bits, pair.state, pair.cache, pair.output.net,
                                         inputs, pair.reader_versions))))
    (work / 'pairs.tsv').write_text('\n'.join(rows) + '\n', encoding='ascii', newline='\n')


def check_rejections(driver, work, text):
    cases = [('disabled', text.replace('extended_state_pairs 1', 'extended_state_pairs 0'),
              'extended state pairs are disabled'),
             ('wrong-pair', text.replace('216 691 0 1', '216 688 0 1'), 'unpaired state records'),
             ('aliased', text.replace('1 3280 1', '1 3279 1'), 'aliasing state slot ranges'),
             ('wrong-phase', text.replace('691 late', '691 early'), 'unsupported action phase'),
             ('late-before-early', text.replace('216 early\n691 late', '691 late\n216 early'),
              'late action precedes its early action'),
             ('reader-before-publish', text.replace('216 early\n691 late\n217 early',
                                                    '217 early\n216 early\n691 late'),
              'net read before final driver'),
             ('unknown-readers', text.replace('50 0 1 1', '50 0 0 1'), 'unknown output boundary readers')]
    for name, mutated, diagnostic in cases:
        require(mutated != text, f'negative packet did not apply: {name}')
        result = invoke(driver, work / f'{name}.prepared', mutated)
        require(result.returncode and not result.stdout and diagnostic in result.stderr,
                f'{name}: {result.stderr.strip()}')
        print(f'PASS rejected {name} with no emitted SI', flush=True)


def measure_cost(work, name):
    obj = work / f'{name}.obj'
    disassembly = subprocess.check_output(['objdump', '-d', obj], text=True, timeout=20)
    headers = subprocess.check_output(['objdump', '-h', obj], text=True, timeout=20)
    (work / f'{name}.asm').write_text(disassembly, encoding='ascii', newline='\n')
    size = re.search(r'^\s+\d+ \.text\s+([0-9a-f]+)', headers, re.MULTILINE)
    require(size, f'{name}: missing .text section')
    instructions = len(re.findall(r'^\s*[0-9a-f]+:\s+(?:[0-9a-f]{2}\s+)+[a-z]',
                                  disassembly, re.MULTILINE))
    print(f'COST {name}: .text={int(size[1], 16)} bytes, objdump instructions={instructions}', flush=True)


def execute(args):
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    cli = args.cli.resolve()
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 digest mismatch')
    root = args.archive.resolve()
    archive = export_run_archive(root, board='rv32im', request_index=2)
    resolver = PortBindings(root, board='rv32im', request_index=2)
    pairs, actions, ports, external, run, refresh = verified_selection(archive, resolver)
    write_enumeration(work, archive, pairs)
    print(f'PASS {archive.board} request {archive.request_index} {archive.source_sha256}: '
          f'{len(pairs)} pairs, {len(actions)} graph actions', flush=True)
    driver = work / 'run_state_pairs_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_state_pairs_test.cc', '-o', driver], check=True, timeout=60)
    check_rejections(driver, work, packet(archive, pairs, actions, ports, external))
    for profile in (False, True):
        mode = 'stopping' if profile else 'archived'
        candidate, published, candidate_bit = candidate_body(
            driver, work, packet(archive, pairs, actions, ports, external, observe_halt=profile), pairs, mode,
        )
        reference = []
        for action in actions:
            if profile and action.index == HALT_BEFORE:
                reference.extend([f'if {load(1, STOP_INPUT)} == 1 {{', 'halt()', '}'])
            reference.extend(run[action.index])
        old_names = [f'vid{pair.output.net}' for pair in pairs]
        for lane, body, outputs, bit, prefix in (
            ('candidate', candidate, published, candidate_bit, 'runin'),
            ('reference', reference, old_names, f'vid{BIT_READER_NET}', 'vid'),
        ):
            name = f'{mode}-{lane}'
            source = program(pairs, external, body, outputs, bit, refresh, prefix, profile)
            tick = fixture_tick(compile_fixture(work, cli, name, source))
            exercise(tick, name, pairs, external, observe_halt=profile)
            measure_cost(work, name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for path in ('archive', 'cli', 'work'):
        parser.add_argument(f'--{path}', type=Path, required=True)
    args = parser.parse_args()
    try:
        execute(args)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL state pairs: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
