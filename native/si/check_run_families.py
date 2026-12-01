#!python3
"""Exercise RV32IM request 2's static-indexer and input-buffer run templates offline."""

import argparse
from collections import defaultdict
from contextlib import contextmanager
import ctypes
from dataclasses import dataclass, replace
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
from time import perf_counter

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.circuit_graph import COMPONENT
from services.si_archive import Rejected, RunArchive, RunPort, component, export_run_archive, sha
from services.si_port_bindings import (
    BusDriver, ConnectedInput, PortBindingRejected, PortBindings, RequestIdentity,
)
from services.si_saved_indexers import read_archived_saved_boards, saved_static_indexers


PLAN_SHA256 = 'f8289ad413798c5b1b065cfd73507e0a4479e273df5f41375e7c50ccd587b28e'
CLI_SHA256 = '5f2de79b91483ede7db648c30258cd672eebe347aac335adaa6f4449f647b6bb'
LLVM_SHA256 = '46a13915e925a41e18714c152896fe1ea2d4cee3a6def0865fddc6b5ac8a5d81'
BASE = 0x18000000000
PAGE_SIZE = 4096
FLAGS = ['-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2']
SI_LABELS = {80: 'com_cc_input_buffer', 101: 'com_static_indexer'}
SELECTIONS = {'legacy50': {101}, '80': {80}, '101': {101}, 'both': {80, 101}}
EXPECTED_COUNTS = {'legacy50': 50, '80': 89, '101': 132, 'both': 221}


@dataclass(frozen=True)
class ObservedAction:
    index: int
    phase: str
    line: int


@dataclass(frozen=True)
class FamilyRecord:
    index: int
    kind: int
    permanent_id: int
    source: RunPort
    output: RunPort
    fields: tuple[int, int, int] | None
    lsb_offset: int | None


@dataclass(frozen=True)
class Selection:
    records: tuple[FamilyRecord, ...]
    external: dict[int, int]
    outside_readers: dict[int, bool]


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise Rejected(reason)


def observed_order(archive: RunArchive) -> tuple[ObservedAction, ...]:
    lines = archive.source[slice(*archive.run_span)].decode('utf-8').splitlines()
    order = []
    seen = set()
    for line_number, line in enumerate(lines):
        match = COMPONENT.fullmatch(line)
        if not match:
            continue
        index = int(match[1])
        require(0 <= index < len(archive.records) and index not in seen,
                f'#{index}: invalid observed action index')
        kind, permanent_id = component(archive.records[index])
        require(permanent_id == int(match[4])
                and SI_LABELS.get(kind, match[2]) == match[2],
                f'#{index}: observed action identity mismatch')
        phase = 'late' if line[match.end(3):match.start(4)].strip() == 'LATE' else 'early'
        order.append(ObservedAction(index, phase, line_number))
        seen.add(index)
    require(len(order) == archive.preorder_index_count == len(archive.records),
            'observed action coverage disagrees with archived records')
    return tuple(order)


def ports_by(archive: RunArchive, key: str) -> dict[int, list[RunPort]]:
    ports = defaultdict(list)
    for port in archive.ports:
        ports[getattr(port, key)].append(port)
    return ports


def read_selection(archive, order, run_dir, name):
    by_record = ports_by(archive, 'record_index')
    by_net = ports_by(archive, 'net')
    indices = {row.index for row in order
               if component(archive.records[row.index])[0] in SELECTIONS[name]}
    if name == 'legacy50':
        # Recover the legacy cohort by its original gate over the saved offset and raw ports.
        candidates = saved_static_indexers(read_archived_saved_boards(run_dir, archive, PLAN_SHA256),
                                           archive.records, indices)
        indices = {index for index in indices
                   if legacy_shape(index, by_record, by_net, candidates[index].lsb_offset)}
        saved = {index: candidates[index] for index in indices}
    else:
        slice_indices = {index for index in indices if component(archive.records[index])[0] == 101}
        saved = (saved_static_indexers(read_archived_saved_boards(run_dir, archive, PLAN_SHA256),
                                       archive.records, slice_indices) if slice_indices else {})
    require(len(indices) == EXPECTED_COUNTS[name], f'wrong fixed cohort size for {name}')
    records = []
    denied = {}
    for action in order:
        index = action.index
        if index not in indices:
            continue
        ports = {(port.direction, port.pin): port for port in by_record[index]}
        if action.phase != 'early' or len(by_record[index]) != 2 or ports.keys() != {
                ('in', 0), ('out', 0)}:
            denied[index] = 'unsupported action phase or family port arity'
            continue
        raw = archive.records[index]
        kind, permanent_id = component(raw)
        fields = None
        offset = None
        if kind == 101:
            fields = (struct.unpack_from('<q', raw, 0xe0)[0],
                      *struct.unpack_from('<QQ', raw, 0xa8))
            config = saved[index]
            require(permanent_id == config.permanent_id, f'#{index}: save binding identity mismatch')
            offset = config.lsb_offset
        records.append(FamilyRecord(index, kind, permanent_id, ports['in', 0],
                                    ports['out', 0], fields, offset))
    return indices, tuple(records), denied


def legacy_shape(index, by_record, by_net, offset):
    inputs = [port for port in by_record[index] if port.direction == 'in']
    outputs = [port for port in by_record[index] if port.direction == 'out']
    if len(inputs) != 1 or len(outputs) != 1:
        return False
    source, = inputs
    output, = outputs
    if not (source.bits == 32 and output.bits in (1, 8) and 0 <= offset <= 32 - output.bits):
        return False
    return all(port.net > 1 and all(peer.bits == port.bits for peer in by_net[port.net])
               and sum(peer.direction == 'out' for peer in by_net[port.net]) == 1
               and any(peer.direction == 'in' for peer in by_net[port.net])
               for port in (source, output))


def bind_ports(archive, run_dir, records, denied):
    ports = PortBindings(run_dir / 'request', board=archive.board,
                         request_index=archive.request_index)
    identity = RequestIdentity.from_archive(archive)
    result = {}
    for row in records:
        try:
            bound = ports.record(row.index, identity=identity)
            require(bound.input.port == row.source, f'#{row.index}: input binding mismatch')
            if len(bound.output.drivers) != 1 or bound.output.settlement is not None:
                raise PortBindingRejected(f'net {bound.output.net}: unsupported family output bus')
            require(bound.output.drivers[0].port == row.output,
                    f'#{row.index}: output binding mismatch')
        except PortBindingRejected as error:
            denied[row.index] = str(error)
            continue
        result[row.index] = bound
    return result


def input_drivers(binding):
    if not isinstance(binding.input, ConnectedInput):
        return ()
    return tuple(driver.port.record_index for driver in binding.input.net.drivers)


def project(records, indices, bindings, denied):
    for row in records:
        if row.index in denied:
            continue
        drivers = input_drivers(bindings[row.index])
        blocked = [index for index in drivers if index in indices and index in denied]
        if blocked:
            denied[row.index] = f'input net {row.source.net} depends on rejected records {blocked}'
    accepted = tuple(row for row in records if row.index not in denied)
    selected = {row.index for row in accepted}
    external = {}
    outside_readers = {}
    for row in accepted:
        binding = bindings[row.index]
        drivers = input_drivers(binding)
        if drivers and not any(index in selected for index in drivers):
            external[row.source.net] = row.source.bits
        outside_readers[row.index] = any(
            reader.refresh_loads or any(action.record_index not in selected
                                       for action in reader.run_value_reads
                                       + reader.run_validity_reads)
            for reader in binding.output.boundary.readers
        )
    return Selection(accepted, dict(sorted(external.items())), outside_readers)


def prepared_text(archive, selection):
    records = selection.records
    identity = (archive.exe_sha256, archive.board, archive.session_id, archive.pid,
                archive.request_index, archive.source_sha256)
    rows = [('prepared_run', 1), ('identity', *identity), ('observed_region',),
            ('records', len(records))]
    rows.extend((row.index, row.kind, row.permanent_id) for row in records)
    rows.append(('ports', 2 * len(records)))
    rows.extend((port.record_index, port.direction, port.pin, port.net, port.bits)
                for row in records for port in (row.source, row.output))
    rows.extend([('slots', 0), ('actions', len(records))])
    rows.extend((row.index, 'early') for row in records)
    rows.extend(('saved_static_indexer', *row.fields, row.index, row.permanent_id, row.lsb_offset)
                for row in records if row.fields is not None)
    rows.append(('external_input_nets', len(selection.external)))
    rows.extend((net,) for net in selection.external)
    rows.append(('output_boundaries', len(records)))
    rows.extend((row.index, row.output.pin, 1, int(selection.outside_readers[row.index]))
                for row in records)
    rows.append(('end',))
    return ''.join(' '.join(map(str, row)) + '\n' for row in rows)


def invoke(driver, path, text):
    path.write_text(text, encoding='ascii', newline='\n')
    return subprocess.run([driver, path], capture_output=True, text=True, timeout=20)


def emit_candidate(archive, driver, work, records, indices, bindings, denied):
    selection = project(records, indices, bindings, denied)
    require(selection.records, 'no viable family records')
    result = invoke(driver, work / 'combined.prepared', prepared_text(archive, selection))
    if result.returncode != 0:
        print(f'COMBINED rejected: {result.stderr.strip()}', flush=True)
        for row in selection.records:
            individual = project((row,), {row.index}, bindings, {})
            one = invoke(driver, work / f'record-{row.index}.prepared',
                         prepared_text(archive, individual))
            if one.returncode != 0:
                denied[row.index] = one.stderr.strip()
                require(denied[row.index] and not one.stdout,
                        f'#{row.index}: native rejection without diagnostic or with partial SI')
        selection = project(records, indices, bindings, denied)
        require(selection.records, 'all family records rejected')
        result = invoke(driver, work / 'accepted.prepared', prepared_text(archive, selection))
    require(result.returncode == 0, f'projected production graph rejected: {result.stderr.strip()}')
    region, values = emitted_region(result.stdout, selection)
    return selection, region, values


def emitted_region(stdout, selection):
    lines = stdout.splitlines()
    mapping = []
    for line in lines[:len(selection.records)]:
        match = re.fullmatch(r'RESULT (\d+) (\d+)', line)
        require(match, f'invalid native output mapping: {line}')
        mapping.append(tuple(map(int, match.groups())))
    require([index for index, _ in mapping] == [row.index for row in selection.records],
            'native graph changed observed action order or output identity')
    return lines[len(mapping):], [value for _, value in mapping]


def reference_body(archive, order):
    """Retrieve indexed body bytes only for the independent reference lane."""
    lines = archive.source[slice(*archive.run_span)].decode('utf-8').splitlines()
    return {action.index: [line.strip() for line in lines[action.line + 1:stop] if line.strip()]
            for action, stop in zip(order, [*(row.line for row in order[1:]), len(lines)],
                                    strict=True)}


def reference_check(row, body):
    src, dst = row.source, row.output
    if row.kind == 101:
        offset = max(-64, min(64, row.lsb_offset))
        inp = f'(U{src.bits} vid{src.net})'
        value = f'({inp} >> {offset})' if offset > 0 else f'({inp}) << {-offset}'
    elif src.net == 1 and src.bits == 0:
        value = '0x0'
    elif src.bits == dst.bits:
        value = f'vid{src.net}'
    else:
        value = f'((U{src.bits} vid{src.net}))'
    expected = [f'var vid{dst.net} = U{dst.bits} (U{dst.bits} {value})']
    require(body == expected, f'#{row.index}: reference body {body!r} != {expected!r}')


def write_report(path, records, archive, indices, denied, reference):
    rows = ['record\tkind\tgraph\treason\treference']
    accepted = {row.index for row in records}
    for index in sorted(indices):
        kind = component(archive.records[index])[0]
        status = 'emitted' if index in accepted else 'rejected'
        rows.append(f'{index}\t{kind}\t{status}\t{denied.get(index, "")}\t{reference[index]}')
    path.write_text('\n'.join(rows) + '\n', encoding='utf-8', newline='\n')


def program(selection, region, results, prefix):
    inputs = [f'let {prefix}{net} = load(<U{width}>, #TEST_BASE + {8 * position})'
              for position, (net, width) in enumerate(selection.external.items())]
    output_base = 8 * len(inputs)
    stores = [f'store(#TEST_BASE + {output_base + 8 * position}, U64 ({value}))'
              for position, value in enumerate(results)]
    return '\n'.join([f'const #TEST_BASE = Ptr {BASE:#x}', 'run_sim: while true {', *inputs,
                      *region, *stores, 'break', '}', ''])


def mask(width):
    return (1 << width) - 1


def expected_outputs(selection, values):
    nets = dict(zip(selection.external, values, strict=True))
    results = []
    for row in selection.records:
        value = nets[row.source.net] if row.source.net > 1 else 0
        if row.kind == 101:
            offset = max(-64, min(64, row.lsb_offset))
            # Assemble the expected value from matching bit positions independently of SI casts.
            value = sum(1 << bit for bit in range(row.output.bits)
                        if 0 <= bit + offset < row.source.bits and value & (1 << (bit + offset)))
        else:
            value &= mask(row.output.bits)
        nets[row.output.net] = value
        results.append(value)
    return results


def input_vectors(external):
    generator = random.Random(20261201)
    yield 'zeros', [0 for _ in external]
    yield 'ones', [mask(width) for width in external.values()]
    yield 'highest', [1 << (width - 1) for width in external.values()]
    yield 'lowest', [1 for _ in external]
    for bit in range(max(external.values(), default=0)):
        yield f'bit_{bit}', [1 << bit if bit < width else 0 for width in external.values()]
    for index in range(16):
        yield f'pattern_{index}', [generator.getrandbits(width) for width in external.values()]


def compile_fixture(work, cli, name, source):
    si, obj, dll = (work / f'{name}.{ext}' for ext in ('si', 'obj', 'dll'))
    si.write_text(source, encoding='ascii', newline='\n')
    subprocess.run([cli, '--src', si, '--obj-out', obj, '--timing'], check=True, timeout=30)
    subprocess.run(['g++', *FLAGS, '-shared', '-Wl,--export-all-symbols',
                    'native/si/run_u32_divmod_host.cc', obj, '-o', dll], check=True, timeout=30)
    tick = ctypes.CDLL(str(dll)).tc_main
    tick.argtypes = ()
    tick.restype = None
    return tick


@contextmanager
def fixture_page():
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.VirtualAlloc.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong)
    kernel.VirtualAlloc.restype = ctypes.c_void_p
    kernel.VirtualFree.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong)
    kernel.VirtualFree.restype = ctypes.c_int
    address = kernel.VirtualAlloc(BASE, PAGE_SIZE, 0x3000, 0x04)
    try:
        require(address == BASE, f'cannot allocate fixture page: Win32 {ctypes.get_last_error()}')
        yield address
    finally:
        if address:
            require(kernel.VirtualFree(address, 0, 0x8000), 'cannot release offline fixture page')


def build_and_run(work, cli, selection, name, source):
    tick = compile_fixture(work, cli, name, source)
    require(8 * (len(selection.external) + len(selection.records)) <= PAGE_SIZE,
            'family fixture exceeds allocated page')
    with fixture_page() as address:
        vectors = 0
        for vector, values in input_vectors(selection.external):
            page = bytearray([0xa5] * PAGE_SIZE)
            struct.pack_into(f'<{len(values)}Q', page, 0, *values)
            ctypes.memmove(address, bytes(page), PAGE_SIZE)
            tick()
            actual = ctypes.string_at(address, PAGE_SIZE)
            expected = expected_outputs(selection, values)
            output_base = 8 * len(values)
            for pos, row in enumerate(selection.records):
                got, = struct.unpack_from('<Q', actual, output_base + 8 * pos)
                require(got == expected[pos],
                        f'{name} {vector} #{row.index}: {got:#x} != {expected[pos]:#x}')
            struct.pack_into(f'<{len(expected)}Q', page, output_base, *expected)
            require(actual == page, f'{name} {vector}: modified fixture bytes outside outputs')
            vectors += 1
        print(f'PASS {name} {len(selection.records)} x {vectors} numerical outputs and whole pages',
              flush=True)


def execute(args):
    start = perf_counter()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    cli = args.cli.resolve()
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 tool digest mismatch')
    run_dir = args.run.resolve()
    archive = export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    order = observed_order(archive)
    candidate_archive = replace(archive, source=b'')
    indices, records, denied = read_selection(candidate_archive, order, run_dir, args.selection)
    bindings = bind_ports(candidate_archive, run_dir, records, denied)
    driver = work / 'run_family_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_family_test.cc', '-o', driver], check=True, timeout=60)
    selection, candidate, values = emit_candidate(candidate_archive, driver, work, records,
                                                  indices, bindings, denied)
    raw_reference = reference_body(archive, order)
    reference = dict.fromkeys(indices, 'unverified port shape')
    for row in records:
        reference_check(row, raw_reference[row.index])
        reference[row.index] = 'matched'
    reference_counts = sum(status == 'matched' for status in reference.values())
    print(f'PASS indexed original bodies {reference_counts}/{len(indices)}', flush=True)
    write_report(work / 'records.tsv', selection.records, archive, indices, denied, reference)
    for index, reason in sorted(denied.items()):
        print(f'REJECT #{index}: {reason}')
    if args.require_complete and denied:
        raise Rejected(f'{len(denied)} selected records cannot be emitted; see records.tsv')
    require(not denied and len(selection.records) == reference_counts == len(indices),
            'unexpected record coverage or rejection reason; see records.tsv')
    check_negatives(archive, driver, work, selection, raw_reference)
    body = [line for row in selection.records for line in raw_reference[row.index]]
    for name, region, outputs, prefix in (
            ('candidate', candidate, [f'runv{value}' for value in values], 'runin'),
            ('reference', body, [f'vid{row.output.net}' for row in selection.records], 'vid')):
        build_and_run(work, cli, selection, name, program(selection, region, outputs, prefix))
    if 208 in indices:
        check_bus_read_prefix(archive, driver, work, cli, selection, bindings, raw_reference)
    if args.selection == 'both':
        check_isolated_shift(candidate_archive, driver, work, cli, selection, bindings, raw_reference)
    internal_reads = sum(row.source.net > 1 and row.source.net not in selection.external
                         for row in selection.records)
    print(f'PASS {args.selection}: requested={len(indices)} executed={len(selection.records)} '
          f'rejected={len(denied)} external_nets={len(selection.external)} '
          f'internal_reads={internal_reads} elapsed={perf_counter() - start:.3f}s')


def check_bus_read_prefix(archive, driver, work, cli, selection, bindings, reference):
    row, = (row for row in selection.records if row.index == 208)
    bound = bindings[row.index].input
    require(isinstance(bound, ConnectedInput), '#208: expected connected bus input')
    net = bound.net
    tail = net.settlement
    require(net.net == 2880 and tail is not None and tail.owner.record_index == 16
            and tuple(d.port.record_index for d in net.drivers) == (197, 168),
            '#208: expected archived bus producers and parent tail')
    first, second = net.drivers
    read, = bound.observed_reader.run_value_reads
    require(isinstance(first, BusDriver) and isinstance(second, BusDriver)
            and bound.value_version == second.contribution_end
            and bound.value_version.line < read.line < tail.conflict.line,
            '#208: read does not use the value after both contributions and before the tail')

    # Retain the archived producer and tail statements. The only changed action is the buffer.
    lines = archive.source.decode('utf-8').splitlines()
    prefix = lines[tail.or_init.line - 1:tail.and_init.line]
    for producer in (first, second):
        prefix.extend(lines[producer.guard.line - 1:producer.contribution_end.line])
    suffix = lines[tail.conflict.line - 1:tail.validity.line]
    isolated = project((row,), {row.index}, bindings, {})
    result = invoke(driver, work / 'bus-208.prepared', prepared_text(archive, isolated))
    require(result.returncode == 0, f'#208: isolated graph rejected: {result.stderr.strip()}')
    region, (value,) = emitted_region(result.stdout, isolated)
    # The halt witness records the already captured buffer value on a conflicting tick.
    header = [f'const #TEST_BASE = Ptr {BASE:#x}', 'def halt() None {',
              '    store(#TEST_BASE + 48, load(<U64>, #TEST_BASE + 32))', '}',
              'run_sim: while true {',
              'let vid1723 = load(<U1>, #TEST_BASE)',
              'let vid2323 = load(<U32>, #TEST_BASE + 8)',
              'let vid2860 = load(<U1>, #TEST_BASE + 16)',
              'let vid1851 = load(<U32>, #TEST_BASE + 24)']
    for name, body, output in (
            ('candidate', [f'let runin{net.net} = vid{net.net}', *region], f'runv{value}'),
            ('reference', reference[row.index], f'vid{row.output.net}')):
        source = '\n'.join([*header, *prefix, *body,
                            f'store(#TEST_BASE + 32, U64 ({output}))', *suffix,
                            f'store(#TEST_BASE + 40, U64 zid{net.net})', 'break', '}', ''])
        tick = compile_fixture(work, cli, f'bus-208-{name}', source)
        with fixture_page() as address:
            vectors = 0
            for a, b in ((0, 0), (0, 1), (0x80000001, 0x80000001),
                         (0x80000000, 0x7fffffff), (0xffffffff, 0)):
                for enable_a, enable_b in ((0, 0), (1, 0), (0, 1), (1, 1)):
                    page = bytearray([0xa5] * PAGE_SIZE)
                    struct.pack_into('<4Q', page, 0, enable_a, a, enable_b, b)
                    ctypes.memmove(address, bytes(page), PAGE_SIZE)
                    tick()
                    live = {word for enable, word in ((enable_a, a), (enable_b, b)) if enable}
                    buffer = (a if enable_a else 0) | (b if enable_b else 0)
                    struct.pack_into('<2Q', page, 32, buffer, bool(live))
                    if len(live) > 1:
                        struct.pack_into('<Q', page, 48, buffer)
                    require(ctypes.string_at(address, PAGE_SIZE) == page,
                            f'{name} #208: wrong value, validity or halt witness for '
                            f'({enable_a}, {a:#x}, {enable_b}, {b:#x})')
                    vectors += 1
        print(f'PASS bus-208-{name} {vectors} whole pages with value, validity and halt order',
              flush=True)


def check_isolated_shift(archive, driver, work, cli, selection, bindings, reference):
    # The archived upstream buffer supplies zero, so the composed run masks a sign reversal.
    index = 417
    row, = (row for row in selection.records if row.index == index)
    isolated = project((row,), {index}, bindings, {})
    opposite = replace(isolated, records=(replace(row, lsb_offset=-row.lsb_offset),))
    distinguished = sum(expected_outputs(isolated, values) != expected_outputs(opposite, values)
                        for _, values in input_vectors(isolated.external))
    require(distinguished > 0, f'#{index}: isolated test does not distinguish shift direction')
    result = invoke(driver, work / f'isolated-{index}.prepared', prepared_text(archive, isolated))
    require(result.returncode == 0, f'#{index}: isolated graph rejected: {result.stderr.strip()}')
    region, (value,) = emitted_region(result.stdout, isolated)
    for name, body, outputs, prefix in (
            ('candidate', region, [f'runv{value}'], 'runin'),
            ('reference', reference[index], [f'vid{row.output.net}'], 'vid')):
        source = program(isolated, body, outputs, prefix)
        build_and_run(work, cli, isolated, f'isolated-{index}-{name}', source)
    print(f'PASS isolated #{index}: {distinguished} vectors distinguish reversed shift direction')


def check_negatives(archive, driver, work, selection, reference):
    packet = prepared_text(archive, selection)
    tests = [('version', packet.replace('prepared_run 1\n', 'prepared_run 0\n', 1),
              'unsupported PreparedRequest format version')]
    slices = [row for row in selection.records if row.kind == 101]
    if slices:
        row = slices[0]
        line = ' '.join(map(str, ('saved_static_indexer', *row.fields, row.index,
                                  row.permanent_id, row.lsb_offset)))
        wrong = line.rsplit(' ', 2)[0] + f' 0 {row.lsb_offset}'
        tests.append(('wrong-save', packet.replace(line, wrong, 1), 'binding identity mismatch'))
    buffers = [row for row in selection.records if row.kind == 80]
    if buffers:
        row = buffers[0]
        flag = int(selection.outside_readers[row.index])
        line = f'\n{row.index} 0 1 {flag}\n'
        tests.append(('unknown-boundary', packet.replace(line, f'\n{row.index} 0 0 {flag}\n', 1),
                      'unknown input buffer boundary readers'))
    for name, text, diagnostic in tests:
        require(text != packet, f'{name}: negative packet mutation did not apply')
        result = invoke(driver, work / f'{name}.prepared', text)
        require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
                f'{name}: expected {diagnostic}, got {result.stderr.strip()}')
        print(f'PASS rejected {name}: {result.stderr.strip()}')
    for row in slices:
        if row.lsb_offset == 0:
            continue
        opposite = replace(row, lsb_offset=-row.lsb_offset)
        try:
            reference_check(opposite, reference[row.index])
        except Rejected:
            print(f'PASS rejected opposite saved shift direction by original body at #{row.index}')
            break
        raise Rejected(f'#{row.index}: original body oracle accepted reversed shift direction')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('run', 'cli', 'work'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    parser.add_argument('--selection', choices=SELECTIONS, required=True)
    parser.add_argument('--require-complete', action='store_true')
    args = parser.parse_args()
    try:
        execute(args)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL family fixture: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
