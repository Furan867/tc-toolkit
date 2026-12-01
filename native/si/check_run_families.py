#!python3
"""Run registered pure-template families against RV32IM request 2 offline."""

import argparse
from collections import defaultdict
from collections.abc import Callable, Mapping
from contextlib import contextmanager
import ctypes
from dataclasses import dataclass, replace
from importlib import import_module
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
    BusDriver, ConnectedInput, DisconnectedInput, NetBinding, PortBindingRejected, PortBindings,
    RequestIdentity,
)
from services.si_saved_indexers import read_archived_saved_boards, saved_static_indexers


PLAN_SHA256 = 'f8289ad413798c5b1b065cfd73507e0a4479e273df5f41375e7c50ccd587b28e'
CLI_SHA256 = '5f2de79b91483ede7db648c30258cd672eebe347aac335adaa6f4449f647b6bb'
LLVM_SHA256 = '46a13915e925a41e18714c152896fe1ea2d4cee3a6def0865fddc6b5ac8a5d81'
BASE = 0x18000000000
PAGE_SIZE = 4096
FLAGS = ['-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2']
LEGACY_SELECTIONS = {
    'legacy50': ({101}, 50), '80': ({80}, 89), '101': ({101}, 132), 'both': ({80, 101}, 221),
}


@dataclass(frozen=True)
class ObservedAction:
    index: int
    phase: str
    line: int


@dataclass(frozen=True)
class SavedConstant:
    word_size: int
    config_length: int
    setting: int


@dataclass(frozen=True)
class FamilyRecord:
    index: int
    kind: int
    permanent_id: int
    phase: str
    inputs: tuple[RunPort, ...]
    outputs: tuple[RunPort, ...]
    fields: tuple[int, int, int] | None = None
    lsb_offset: int | None = None
    saved_constant: SavedConstant | None = None
    static_eval_fields: tuple[int, int] | None = None


@dataclass(frozen=True)
class FamilySpec:
    label: str
    evaluate: Callable[[FamilyRecord, Mapping[int, int]], Mapping[int, int]]
    check_reference: Callable[[FamilyRecord, list[str]], None]
    observed_outputs: Callable[[FamilyRecord], tuple[RunPort, ...]] | None = None
    prepare: Callable[[RunArchive, Path, tuple[FamilyRecord, ...]], Mapping[int, SavedConstant]] | None = None
    configuration_inputs: Callable[[FamilyRecord], tuple[RunPort, ...]] | None = None
    prepare_record: Callable[[bytes, FamilyRecord], FamilyRecord] | None = None


@dataclass(frozen=True)
class RecordBindings:
    inputs: tuple[ConnectedInput | DisconnectedInput, ...]
    outputs: tuple[NetBinding, ...]


@dataclass(frozen=True)
class Selection:
    records: tuple[FamilyRecord, ...]
    external: dict[int, int]
    outside_readers: dict[tuple[int, int], bool]

    @property
    def output_ports(self) -> tuple[RunPort, ...]:
        return tuple(port for record in self.records for port in record.outputs
                     if (port.record_index, port.pin) in self.outside_readers)


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise Rejected(reason)


def observed_order(archive: RunArchive, families: Mapping[int, FamilySpec] | None = None
                   ) -> tuple[ObservedAction, ...]:
    if families is None:
        families = LEGACY_FAMILIES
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
        spec = families.get(kind)
        require(permanent_id == int(match[4]) and (spec is None or spec.label == match[2]),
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


def read_selection(archive, order, run_dir, kinds, expected_count, *, legacy50=False):
    by_record = ports_by(archive, 'record_index')
    by_net = ports_by(archive, 'net')
    indices = {row.index for row in order if component(archive.records[row.index])[0] in kinds}
    slice_indices = {index for index in indices if component(archive.records[index])[0] == 101}
    saved = (saved_static_indexers(read_archived_saved_boards(run_dir, archive, PLAN_SHA256),
                                  archive.records, slice_indices) if slice_indices else {})
    if legacy50:
        # Recover the legacy cohort by its original gate over the saved offset and raw ports.
        indices = {index for index in indices
                   if legacy_shape(index, by_record, by_net, saved[index].lsb_offset)}
    require(len(indices) == expected_count,
            f'wrong cohort size for kinds {sorted(kinds)}: {len(indices)} != {expected_count}')
    records = []
    for action in order:
        index = action.index
        if index not in indices:
            continue
        ports = by_record[index]
        inputs = tuple(sorted((port for port in ports if port.direction == 'in'),
                              key=lambda port: port.pin))
        outputs = tuple(sorted((port for port in ports if port.direction == 'out'),
                               key=lambda port: port.pin))
        raw = archive.records[index]
        kind, permanent_id = component(raw)
        fields = None
        offset = None
        if index in saved:
            fields = (struct.unpack_from('<q', raw, 0xe0)[0],
                      *struct.unpack_from('<QQ', raw, 0xa8))
            config = saved[index]
            require(permanent_id == config.permanent_id, f'#{index}: save binding identity mismatch')
            offset = config.lsb_offset
        records.append(FamilyRecord(index, kind, permanent_id, action.phase, inputs, outputs,
                                    fields, offset))
    return indices, tuple(records)


def prepare_families(archive, run_dir, records, families):
    groups = defaultdict(list)
    for row in records:
        prepare = families[row.kind].prepare
        if prepare is not None:
            groups[prepare].append(row)
    saved = {}
    for prepare, rows in groups.items():
        configs = prepare(archive, run_dir, tuple(rows))
        require(configs.keys() <= {row.index for row in rows},
                'saved constant binding references a record outside its family selection')
        saved.update(configs)
    prepared = []
    for row in records:
        prepare_record = families[row.kind].prepare_record
        if prepare_record is not None:
            row = prepare_record(archive.records[row.index], row)
        if row.index in saved:
            row = replace(row, saved_constant=saved[row.index])
        prepared.append(row)
    return tuple(prepared)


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


def bind_ports(archive, run_dir, records, denied, families):
    ports = PortBindings(run_dir / 'request', board=archive.board,
                         request_index=archive.request_index)
    identity = RequestIdentity.from_archive(archive)
    result = {}
    for row in records:
        select_outputs = families[row.kind].observed_outputs
        observed = row.outputs if select_outputs is None else select_outputs(row)
        require(len(set(observed)) == len(observed) and set(observed) <= set(row.outputs),
                f'#{row.index}: observed outputs must be distinct original output ports')
        try:
            if row.kind in LEGACY_FAMILIES:
                bound = ports.record(row.index, identity=identity)
                require((bound.input.port,) == row.inputs,
                        f'#{row.index}: input binding mismatch')
                inputs = (bound.input,)
                outputs = (bound.output,)
            else:
                configure = families[row.kind].configuration_inputs
                configuration = () if configure is None else configure(row)
                require(len(set(configuration)) == len(configuration)
                        and set(configuration) <= set(row.inputs),
                        f'#{row.index}: invalid configuration input selection')
                for port in configuration:
                    ports.configuration_input(port, identity=identity)
                inputs = tuple(ports.input(port, identity=identity) for port in row.inputs
                               if port not in configuration)
                outputs = tuple(ports.net(port.net, identity=identity) for port in observed)
            for port, net in zip(observed, outputs, strict=True):
                if len(net.drivers) != 1 or net.settlement is not None:
                    raise PortBindingRejected(f'net {net.net}: unsupported family output bus')
                if net.drivers[0].port != port or not net.boundary.complete:
                    raise PortBindingRejected(f'net {net.net}: unproven output pin or readers')
        except PortBindingRejected as error:
            prefix = '' if row.kind in LEGACY_FAMILIES else f'record #{row.index}: '
            denied[row.index] = prefix + str(error)
            continue
        result[row.index] = RecordBindings(inputs, outputs)
    return result


def input_drivers(binding: ConnectedInput) -> tuple[int, ...]:
    return tuple(driver.port.record_index for driver in binding.net.drivers)


def project(records, indices, bindings, denied):
    for row in records:
        if row.index in denied:
            continue
        for pin in bindings[row.index].inputs:
            if isinstance(pin, DisconnectedInput):
                continue
            blocked = [index for index in input_drivers(pin) if index in indices and index in denied]
            if blocked:
                denied[row.index] = f'input net {pin.port.net} depends on rejected records {blocked}'
                break
    accepted = tuple(row for row in records if row.index not in denied)
    selected = {row.index for row in accepted}
    external = {}
    outside_readers = {}
    for row in accepted:
        binding = bindings[row.index]
        for pin in binding.inputs:
            if isinstance(pin, ConnectedInput) and not selected.intersection(input_drivers(pin)):
                external[pin.port.net] = pin.port.bits
        for net in binding.outputs:
            port = net.drivers[0].port
            outside_readers[row.index, port.pin] = any(
                reader.refresh_loads or any(action.record_index not in selected
                                           for action in reader.run_value_reads
                                           + reader.run_validity_reads)
                for reader in net.boundary.readers
            )
    return Selection(accepted, dict(sorted(external.items())), outside_readers)


def prepared_text(archive, selection):
    records = selection.records
    identity = (archive.exe_sha256, archive.board, archive.session_id, archive.pid,
                archive.request_index, archive.source_sha256)
    rows = [('prepared_run', 1), ('identity', *identity), ('observed_region',),
            ('records', len(records))]
    rows.extend((row.index, row.kind, row.permanent_id) for row in records)
    ports = [port for row in records for port in (*row.inputs, *row.outputs)]
    rows.append(('ports', len(ports)))
    rows.extend((port.record_index, port.direction, port.pin, port.net, port.bits) for port in ports)
    rows.extend([('slots', 0), ('actions', len(records))])
    rows.extend((row.index, row.phase) for row in records)
    saved = [row for row in records if row.lsb_offset is not None]
    rows.append(('saved_static_indexers', len(saved)))
    rows.extend((*row.fields, row.index, row.permanent_id, row.lsb_offset) for row in saved)
    configured = [row for row in records if row.fields is not None and row.lsb_offset is None]
    rows.append(('configured_static_indexers', len(configured)))
    rows.extend((row.index, *row.fields) for row in configured)
    static_evals = [row for row in records if row.static_eval_fields is not None]
    rows.append(('static_evals', len(static_evals)))
    rows.extend((row.index, *row.static_eval_fields) for row in static_evals)
    constants = [row for row in records if row.saved_constant is not None]
    rows.append(('saved_constants', len(constants)))
    for row in constants:
        config = row.saved_constant
        rows.append((row.index, row.permanent_id, config.word_size, config.config_length,
                     config.setting))
    rows.append(('external_input_nets', len(selection.external)))
    rows.extend((net,) for net in selection.external)
    rows.append(('output_boundaries', len(selection.outside_readers)))
    rows.extend((record, pin, 1, int(outside))
                for (record, pin), outside in selection.outside_readers.items())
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
    for line in lines[:len(selection.output_ports)]:
        match = re.fullmatch(r'RESULT (\d+) (\d+) (\d+)', line)
        require(match is not None, f'invalid native output mapping: {line}')
        mapping.append(tuple(map(int, match.groups())))
    require([(index, pin) for index, pin, _ in mapping] == [
        (port.record_index, port.pin) for port in selection.output_ports
    ], 'native graph changed observed output identity or order')
    region = lines[len(mapping):]
    require(not any(line.startswith('RESULT ') for line in region), 'extra native output mapping')
    return region, [value for _, _, value in mapping]


def reference_body(archive, order):
    """Retrieve indexed body bytes only for the independent reference lane."""
    lines = archive.source[slice(*archive.run_span)].decode('utf-8').splitlines()
    return {action.index: [line.strip() for line in lines[action.line + 1:stop] if line.strip()]
            for action, stop in zip(order, [*(row.line for row in order[1:]), len(lines)],
                                    strict=True)}


def legacy_reference_check(row, body):
    src, = row.inputs
    dst, = row.outputs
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


def legacy_evaluate(row, inputs):
    source, = row.inputs
    output, = row.outputs
    value = inputs[source.pin]
    if row.kind == 101:
        offset = max(-64, min(64, row.lsb_offset))
        # Assemble the expected value from matching bit positions independently of SI casts.
        value = sum(1 << bit for bit in range(output.bits)
                    if 0 <= bit + offset < source.bits and value & (1 << (bit + offset)))
    else:
        value &= mask(output.bits)
    return {output.pin: value}


LEGACY_FAMILIES = {
    80: FamilySpec('com_cc_input_buffer', legacy_evaluate, legacy_reference_check),
    101: FamilySpec('com_static_indexer', legacy_evaluate, legacy_reference_check),
}


def expected_outputs(selection, values, families):
    nets = dict(zip(selection.external, values, strict=True))
    results = []
    for row in selection.records:
        spec = families[row.kind]
        configuration = () if spec.configuration_inputs is None else spec.configuration_inputs(row)
        inputs = {port.pin: nets[port.net] if port.net > 1 else 0 for port in row.inputs
                  if port not in configuration}
        outputs = spec.evaluate(row, inputs)
        observed = tuple(port for port in row.outputs
                         if (row.index, port.pin) in selection.outside_readers)
        require(outputs.keys() == {port.pin for port in observed},
                f'#{row.index}: numerical oracle returned wrong output pins')
        for port in observed:
            value = outputs[port.pin]
            require(isinstance(value, int) and 0 <= value <= mask(port.bits),
                    f'#{row.index} pin {port.pin}: numerical oracle value does not fit U{port.bits}')
            nets[port.net] = value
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
                    'native/si/run_family_host.cc', obj, '-o', dll], check=True, timeout=30)
    return dll


def fixture_tick(dll):
    tick = ctypes.CDLL(str(dll)).tc_main
    tick.argtypes = ()
    tick.restype = None
    return tick


@contextmanager
def fixture_page(size):
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.VirtualAlloc.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong)
    kernel.VirtualAlloc.restype = ctypes.c_void_p
    kernel.VirtualFree.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong)
    kernel.VirtualFree.restype = ctypes.c_int
    address = kernel.VirtualAlloc(BASE, size, 0x3000, 0x04)
    try:
        require(address == BASE, f'cannot allocate fixture page: Win32 {ctypes.get_last_error()}')
        yield address
    finally:
        if address:
            require(kernel.VirtualFree(address, 0, 0x8000), 'cannot release offline fixture page')


def build_and_run(work, cli, selection, name, source, families):
    dll = compile_fixture(work, cli, name, source)
    run_state_page(dll, selection, name, lambda values: expected_outputs(selection, values, families))


def run_state_page(dll, selection, name, evaluate):
    tick = fixture_tick(dll)
    ports = selection.output_ports
    output_base = 8 * len(selection.external)
    used = output_base + 8 * len(ports)
    size = PAGE_SIZE * max(1, (used + PAGE_SIZE - 1) // PAGE_SIZE)
    with fixture_page(size) as address:
        vectors = 0
        for vector, values in input_vectors(selection.external):
            page = bytearray([0xa5] * size)
            struct.pack_into(f'<{len(values)}Q', page, 0, *values)
            expected = evaluate(values)
            ctypes.memmove(address, bytes(page), size)
            tick()
            actual = ctypes.string_at(address, size)
            for pos, (port, wanted) in enumerate(zip(ports, expected, strict=True)):
                got, = struct.unpack_from('<Q', actual, output_base + 8 * pos)
                require(got == wanted, f'{name} {vector} #{port.record_index} pin {port.pin}: '
                        f'{got:#x} != {wanted:#x}')
            struct.pack_into(f'<{len(expected)}Q', page, output_base, *expected)
            require(actual == page, f'{name} {vector}: modified fixture bytes outside outputs')
            vectors += 1
        print(f'PASS {name} {len(selection.records)} records, {len(ports)} outputs x {vectors} '
              f'vectors and whole pages', flush=True)


def execute(args):
    start = perf_counter()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    cli = args.cli.resolve()
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 tool digest mismatch')
    families, kinds, expected_count, expected_rejections = configuration(args)
    run_dir = args.run.resolve()
    archive = export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    order = observed_order(archive, families)
    candidate_archive = replace(archive, source=b'')
    indices, records = read_selection(candidate_archive, order, run_dir, kinds, expected_count,
                                      legacy50=args.registry is None and args.selection == 'legacy50')
    records = prepare_families(candidate_archive, run_dir, records, families)
    denied = {}
    bindings = bind_ports(candidate_archive, run_dir, records, denied, families)
    driver = work / 'run_family_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_family_test.cc', '-o', driver], check=True, timeout=60)
    selection, candidate, values = emit_candidate(candidate_archive, driver, work, records,
                                                  indices, bindings, denied)
    raw_reference = reference_body(archive, order)
    reference = dict.fromkeys(indices, 'unverified port shape')
    for row in records:
        families[row.kind].check_reference(row, raw_reference[row.index])
        reference[row.index] = 'matched'
    reference_counts = sum(status == 'matched' for status in reference.values())
    print(f'PASS indexed original bodies {reference_counts}/{len(indices)}', flush=True)
    write_report(work / 'records.tsv', selection.records, archive, indices, denied, reference)
    for index, reason in sorted(denied.items()):
        print(f'REJECT #{index}: {reason}')
    expected_rejections = {index: reason for index, reason in expected_rejections.items()
                           if args.registry is not None or index in indices}
    require(denied == expected_rejections and reference_counts == len(indices),
            'unexpected record coverage or rejection reason; see records.tsv')
    check_negatives(archive, driver, work, selection, raw_reference, families)
    check_effect_rejection(candidate_archive, driver, work)
    check_omitted_publication(candidate_archive, driver, work)
    body = [line for row in selection.records for line in raw_reference[row.index]]
    candidate_source = program(selection, candidate, [f'runv{value}' for value in values], 'runin')
    reference_source = program(selection, body, [f'vid{port.net}' for port in selection.output_ports],
                               'vid')
    for name, source in (('candidate', candidate_source), ('reference', reference_source)):
        build_and_run(work, cli, selection, name, source, families)
    if args.registry is not None:
        check_mutants = getattr(import_module(args.registry), 'check_mutants', None)
        if check_mutants is not None:
            check_mutants(work, cli, selection, candidate_source, families)
    elif 208 in indices:
        check_bus_read_prefix(archive, driver, work, cli, selection, bindings, raw_reference)
    if args.registry is None and args.selection == 'both':
        check_isolated_shift(candidate_archive, driver, work, cli, selection, bindings, raw_reference)
    internal_reads = sum(isinstance(pin, ConnectedInput) and pin.port.net not in selection.external
                         for row in selection.records for pin in bindings[row.index].inputs)
    print(f'PASS {args.selection}: requested={len(indices)} executed={len(selection.records)} '
          f'rejected={len(denied)} external_nets={len(selection.external)} '
          f'internal_reads={internal_reads} elapsed={perf_counter() - start:.3f}s')
    if args.require_complete and denied:
        raise Rejected(f'{len(denied)} selected records cannot be emitted')


def check_bus_read_prefix(archive, driver, work, cli, selection, bindings, reference):
    row, = (row for row in selection.records if row.index == 208)
    bound, = bindings[row.index].inputs
    require(isinstance(bound, ConnectedInput), '#208: expected connected bus input')
    net = bound.net
    tail = net.settlement
    require(net.net == 2880 and tail is not None and tail.owner.record_index == 16
            and tuple(d.port.record_index for d in net.drivers) == (197, 168),
            '#208: expected archived bus producers and parent tail')
    first, second = net.drivers
    output_port, = row.outputs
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
            ('reference', reference[row.index], f'vid{output_port.net}')):
        source = '\n'.join([*header, *prefix, *body,
                            f'store(#TEST_BASE + 32, U64 ({output}))', *suffix,
                            f'store(#TEST_BASE + 40, U64 zid{net.net})', 'break', '}', ''])
        tick = fixture_tick(compile_fixture(work, cli, f'bus-208-{name}', source))
        with fixture_page(PAGE_SIZE) as address:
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
    distinguished = sum(expected_outputs(isolated, values, LEGACY_FAMILIES)
                        != expected_outputs(opposite, values, LEGACY_FAMILIES)
                        for _, values in input_vectors(isolated.external))
    require(distinguished > 0, f'#{index}: isolated test does not distinguish shift direction')
    result = invoke(driver, work / f'isolated-{index}.prepared', prepared_text(archive, isolated))
    require(result.returncode == 0, f'#{index}: isolated graph rejected: {result.stderr.strip()}')
    region, (value,) = emitted_region(result.stdout, isolated)
    output, = row.outputs
    for name, body, outputs, prefix in (
            ('candidate', region, [f'runv{value}'], 'runin'),
            ('reference', reference[index], [f'vid{output.net}'], 'vid')):
        source = program(isolated, body, outputs, prefix)
        build_and_run(work, cli, isolated, f'isolated-{index}-{name}', source, LEGACY_FAMILIES)
    print(f'PASS isolated #{index}: {distinguished} vectors distinguish reversed shift direction')


def check_negatives(archive, driver, work, selection, reference, families):
    packet = prepared_text(archive, selection)
    tests = [('version', packet.replace('prepared_run 1\n', 'prepared_run 0\n', 1),
              'unsupported PreparedRequest format version')]
    slices = [row for row in selection.records if row.lsb_offset is not None]
    if slices:
        row = slices[0]
        line = ' '.join(map(str, (*row.fields, row.index, row.permanent_id, row.lsb_offset)))
        wrong = line.rsplit(' ', 2)[0] + f' 0 {row.lsb_offset}'
        tests.append(('wrong-save', packet.replace(line, wrong, 1), 'binding identity mismatch'))
    checks = [row for row in selection.records if row.saved_constant is not None]
    if checks:
        row = checks[0]
        config = row.saved_constant
        line = f'\n{row.index} {row.permanent_id} {config.word_size} {config.config_length} {config.setting}\n'
        wrong = f'\n{row.index} 0 {config.word_size} {config.config_length} {config.setting}\n'
        tests.append(('wrong-constant-id', packet.replace(line, wrong, 1),
                      'saved constant binding identity mismatch'))
    if selection.output_ports:
        port = selection.output_ports[0]
        flag = int(selection.outside_readers[port.record_index, port.pin])
        line = f'\n{port.record_index} {port.pin} 1 {flag}\n'
        require(packet.count(line) == 1, 'ambiguous fixture boundary row')
        tests.append(('unknown-boundary', packet.replace(
            line, f'\n{port.record_index} {port.pin} 0 {flag}\n', 1), 'boundary'))
        tests.append(('wrong-output-pin', packet.replace(
            line, f'\n{port.record_index} 4294967295 1 {flag}\n', 1), 'FAIL family fixture:'))
    config_ports = [port for row in selection.records for port in row.outputs
                    if (port.record_index, port.pin) not in selection.outside_readers]
    if config_ports:
        port = config_ports[0]
        boundary_count = len(selection.outside_readers)
        mislabeled = packet.replace(f'\noutput_boundaries {boundary_count}\n',
                                    f'\noutput_boundaries {boundary_count + 1}\n', 1)
        mislabeled = mislabeled.removesuffix('end\n') + f'{port.record_index} {port.pin} 1 0\nend\n'
        tests.append(('config-as-output', mislabeled,
                      'boundary binding did not resolve to a settled output'))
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
            families[row.kind].check_reference(opposite, reference[row.index])
        except Rejected:
            print(f'PASS rejected opposite saved shift direction by original body at #{row.index}')
            break
        raise Rejected(f'#{row.index}: original body oracle accepted reversed shift direction')


def check_effect_rejection(archive, driver, work):
    # The shared switch net has a guarded halt once its last driver settles.
    synthetic = replace(archive, board='family-effect-test', session_id='synthetic',
                        source_sha256='synthetic')
    switches = tuple(FamilyRecord(
        index, 12, index, 'early', (RunPort(index, 'in', 0, 100, 1),
                                    RunPort(index, 'in', 1, data, 1)),
        (RunPort(index, 'out', 0, 103, 1),),
    ) for index, data in ((1, 101), (2, 102)))
    gate = FamilyRecord(3, 3, 3, 'early', (RunPort(3, 'in', 0, 103, 1),),
                        (RunPort(3, 'out', 0, 104, 1),))
    selection = Selection((*switches, gate), {100: 1, 101: 1, 102: 1},
                          {(2, 0): False, (3, 0): True})
    result = invoke(driver, work / 'guarded-halt.prepared', prepared_text(synthetic, selection))
    require(result.returncode != 0 and not result.stdout
            and 'family fixture cannot observe graph effects' in result.stderr,
            f'guarded halt was not rejected as an effect: {result.stderr.strip()}')
    print(f'PASS rejected guarded halt: {result.stderr.strip()}')


def check_omitted_publication(archive, driver, work):
    synthetic = replace(archive, board='family-output-test', session_id='synthetic',
                        source_sha256='synthetic')
    on = FamilyRecord(1, 2, 1, 'early', (), (RunPort(1, 'out', 0, 100, 1),))
    gate = FamilyRecord(2, 3, 2, 'early', (RunPort(2, 'in', 0, 100, 1),),
                        (RunPort(2, 'out', 0, 101, 1),))
    selection = Selection((on, gate), {}, {(2, 0): True})
    result = invoke(driver, work / 'omitted-publication.prepared',
                    prepared_text(synthetic, selection))
    require(result.returncode != 0 and not result.stdout
            and 'family result did not preserve complete output boundary evidence' in result.stderr,
            f'ordinary output was accepted as a configuration pin: {result.stderr.strip()}')
    print(f'PASS rejected omitted publication: {result.stderr.strip()}')


def configuration(args):
    if args.registry is None:
        require(args.selection in LEGACY_SELECTIONS, 'unknown legacy selection')
        require(args.expected_count is None and not args.expect_rejection,
                'coverage overrides require a family registry')
        kinds, count = LEGACY_SELECTIONS[args.selection]
        return LEGACY_FAMILIES, kinds, count, {}
    families = getattr(import_module(args.registry), 'FAMILIES', None)
    require(isinstance(families, Mapping) and families, 'module must export a FAMILIES mapping')
    kinds = {int(kind) for kind in args.selection.split(',')}
    require(kinds <= families.keys(), 'selection contains unregistered kinds')
    for kind in kinds:
        spec = families[kind]
        require(isinstance(spec.label, str) and spec.label.startswith('com_')
                and callable(spec.evaluate) and callable(spec.check_reference),
                f'kind {kind} has an invalid family registration')
    require(args.expected_count is not None and args.expected_count > 0,
            'a custom selection requires a positive --expected-count')
    rejected = {}
    for item in args.expect_rejection:
        index, separator, reason = item.partition('=')
        require(separator and reason and index.isdecimal() and int(index) not in rejected,
                f'invalid expected rejection: {item}')
        rejected[int(index)] = reason
    return families, kinds, args.expected_count, rejected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('run', 'cli', 'work'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    parser.add_argument('--selection', required=True,
                        help='legacy50, 101, 80, both, or registered kinds separated by commas')
    parser.add_argument('--registry', help='Python module exporting FAMILIES')
    parser.add_argument('--expected-count', type=int)
    parser.add_argument('--expect-rejection', action='append', default=[], metavar='RECORD=REASON')
    parser.add_argument('--require-complete', action='store_true')
    args = parser.parse_args()
    try:
        execute(args)
    except (AttributeError, ImportError, OSError, ValueError, RuntimeError,
            subprocess.SubprocessError) as error:
        print(f'FAIL family fixture: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
