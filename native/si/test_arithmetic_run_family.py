#!python3
"""Validate every archived arithmetic pin and exercise the emitted SI offline."""

import argparse
from collections import Counter, defaultdict
from dataclasses import replace
from pathlib import Path
from struct import unpack_from
import subprocess
from types import SimpleNamespace
from unittest.mock import patch

import check_run_families as shared
from arithmetic_run_family import (
    ADD, DECODER_2, DECODER_3, FAMILIES, MUL, check_refresh_reference, output_value_bits,
)
from services.si_archive import Rejected


COUNTS = {ADD: 7, MUL: 1, DECODER_2: 1, DECODER_3: 1}


def check_reference_mutation(row, body, check):
    if row.kind == ADD:
        before, after = ' >> 32)', ' >> 31)'
    elif row.kind == MUL:
        before, after = ' * ', ' + '
    else:
        before, after = f'val{row.index} == 0', f'val{row.index} == 1'
    mutated = [line.replace(before, after) for line in body]
    shared.require(mutated != body, f'#{row.index}: reference mutation did not apply')
    try:
        check(row, mutated)
    except Rejected:
        return
    raise Rejected(f'#{row.index}: reference accepted mutated arithmetic')


def audit_archive(run_dir):
    archive = shared.export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    order = shared.observed_order(archive, FAMILIES)
    _, rows = shared.read_selection(archive, order, run_dir, FAMILIES, sum(COUNTS.values()))
    shared.require(Counter(row.kind for row in rows) == COUNTS, 'wrong per-kind archived counts')
    run = shared.reference_body(archive, order)
    refresh_archive = replace(archive, run_span=archive.refresh_span)
    refresh = shared.reference_body(refresh_archive, shared.observed_order(refresh_archive, FAMILIES))
    peers = defaultdict(list)
    for port in archive.ports:
        if port.net > 1:
            peers[port.net].append(port)
    lines = ['record\tkind\trecord_e0\tdirection\tpin\tnet\traw_bits\tvalue_bits\tpeers']
    for row in rows:
        check_run_reference = FAMILIES[row.kind].check_reference
        check_run_reference(row, run[row.index])
        check_refresh_reference(row, refresh[row.index])
        check_reference_mutation(row, run[row.index], check_run_reference)
        check_reference_mutation(row, refresh[row.index], check_refresh_reference)
        record_width, = unpack_from('<q', archive.records[row.index], 0xe0)
        expected_width = {ADD: 32, MUL: 64, DECODER_2: 2, DECODER_3: 2}[row.kind]
        shared.require(record_width == expected_width, f'#{row.index}: unexpected record +0xe0')
        for port in (*row.inputs, *row.outputs):
            net_peers = [peer for peer in peers[port.net] if peer != port]
            value_bits = (output_value_bits(row.kind, port.pin)
                          if port.direction == 'out' else port.bits)
            if value_bits != port.bits:
                shared.require(port.bits == 2 and value_bits == 1 and not net_peers,
                               f'#{row.index} pin {port.pin}: unsupported peer or width mismatch')
            peer_ids = ','.join(f'{peer.record_index}:{peer.direction}{peer.pin}:{peer.bits}'
                                for peer in net_peers)
            lines.append('\t'.join(map(str, (row.index, row.kind, record_width, port.direction,
                                             port.pin, port.net, port.bits, value_bits, peer_ids))))
    print(f'PASS indexed run and refresh bodies {len(rows)}/{sum(COUNTS.values())}, '
          f'{2 * len(rows)} mutated bodies rejected', flush=True)
    return rows, '\n'.join(lines) + '\n'


def directed_vectors(rows, default_vectors):
    def vectors(external):
        yield from default_vectors(external)
        decoder2, = (row for row in rows if row.kind == DECODER_2)
        decoder3, = (row for row in rows if row.kind == DECODER_3)
        carry_add, = (row for row in rows if row.kind == ADD and row.inputs[2].net > 1)
        for inhibit in range(2):
            for address in range(8):
                requested = {decoder2.inputs[0].net: address % 4,
                             decoder3.inputs[0].net: address,
                             decoder3.inputs[1].net: inhibit}
                yield f'decode_{address}_{inhibit}', [requested.get(net, 0) for net in external]
        lhs, rhs, carry = (port.net for port in carry_add.inputs)
        for cin in range(2):
            requested = {lhs: 0xffffffff, rhs: 0, carry: cin}
            yield f'carry_only_{cin}', [requested.get(net, 0) for net in external]
    return vectors


def check_native_rejections(work, rows):
    driver = work / 'run_family_test.exe'
    packet = (work / 'combined.prepared').read_text(encoding='ascii')
    add, *_ = (row for row in rows if row.kind == ADD and row.inputs[2].net == 1)
    connected, = (row for row in rows if row.kind == ADD and row.inputs[2].net > 1)
    decoder, = (row for row in rows if row.kind == DECODER_3)
    cases = [
        ('disconnected-data', add.inputs[0], '1 0', 'invalid disconnected add port'),
        ('nonzero-disconnected-carry-width', add.inputs[2], '1 1', 'invalid disconnected add port'),
        ('wrong-carry-input-width', connected.inputs[2], f'{connected.inputs[2].net} 2',
         'template input width mismatch'),
        ('wrong-decoder-inhibit-width', decoder.inputs[1], f'{decoder.inputs[1].net} 3',
         'template input width mismatch'),
    ]
    for name, port, width_and_net, diagnostic in cases:
        prefix = f'\n{port.record_index} {port.direction} {port.pin} '
        original = f'{prefix}{port.net} {port.bits}\n'
        shared.require(packet.count(original) == 1, f'{name}: native fixture row missing')
        mutated = packet.replace(original, f'{prefix}{width_and_net}\n')
        result = shared.invoke(driver, work / f'{name}.prepared', mutated)
        shared.require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
                       f'{name}: unexpected diagnostic {result.stderr.strip()}')
        print(f'PASS rejected {name}: {result.stderr.strip()}', flush=True)


def check_normalized_packet(run_dir, cli, work, rows):
    archive = shared.export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    identity = shared.RequestIdentity.from_archive(archive)
    ports = shared.PortBindings(run_dir / 'request', board='rv32im', request_index=2)
    external = {}
    boundaries = {}
    normalized = []
    for row in rows:
        for pin in row.inputs:
            bound = ports.input(pin, identity=identity)
            if isinstance(bound, shared.ConnectedInput):
                external[pin.net] = pin.bits
        outputs = []
        for pin in row.outputs:
            value_bits = output_value_bits(row.kind, pin.pin)
            if pin.bits != value_bits:
                # audit_archive independently tied the peer-free pin to the U1 run and refresh writes.
                outputs.append(replace(pin, bits=value_bits))
                boundaries[row.index, pin.pin] = False
            else:
                net = ports.net(pin.net, identity=identity)
                shared.require(net.drivers[0].port == pin and net.boundary.complete,
                               f'#{row.index} pin {pin.pin}: unproven output')
                outputs.append(pin)
                boundaries[row.index, pin.pin] = bool(net.boundary.readers)
        normalized.append(replace(row, outputs=tuple(outputs)))
    selection = shared.Selection(tuple(normalized), dict(sorted(external.items())), boundaries)
    driver = work / 'run_family_test.exe'
    work.mkdir()
    subprocess.run(['g++', *shared.FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_family_test.cc', '-o', driver], check=True, timeout=60)
    packet = shared.prepared_text(archive, selection)
    result = shared.invoke(driver, work / 'combined.prepared', packet)
    shared.require(result.returncode == 0, result.stderr)
    candidate, values = shared.emitted_region(result.stdout, selection)
    order = shared.observed_order(archive, FAMILIES)
    references = shared.reference_body(archive, order)
    body = [line for row in rows for line in references[row.index]]
    for name, region, outputs, prefix in (
            ('candidate', candidate, [f'runv{value}' for value in values], 'runin'),
            ('reference', body, [f'vid{port.net}' for port in selection.output_ports], 'vid')):
        source = shared.program(selection, region, outputs, prefix)
        shared.build_and_run(work, cli, selection, name, source, FAMILIES)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('run', 'cli', 'work'):
        parser.add_argument(f'--{option}', required=True, type=Path)
    parser.add_argument('--normalized-packet', action='store_true',
                        help='test native graph and O2 with pre-verified U1 output widths')
    args = parser.parse_args()
    try:
        rows, report = audit_archive(args.run)
        args.work.mkdir(parents=True, exist_ok=False)
        (args.work / 'pins.tsv').write_text(report, encoding='ascii', newline='\n')
        work = args.work / 'o2'
        configuration = SimpleNamespace(run=args.run, cli=args.cli, work=work,
                                        registry='arithmetic_run_family',
                                        selection=','.join(map(str, FAMILIES)),
                                        expected_count=sum(COUNTS.values()), expect_rejection=[],
                                        require_complete=True)
        vectors = directed_vectors(rows, shared.input_vectors)
        with patch.object(shared, 'input_vectors', vectors):
            if args.normalized_packet:
                cli = args.cli.resolve()
                for tool, digest in ((cli, shared.CLI_SHA256),
                                     (cli.with_name('LLVM-C.dll'), shared.LLVM_SHA256)):
                    shared.require(shared.sha(tool.read_bytes()) == digest,
                                   f'{tool}: fixed simplexc/O2 tool digest mismatch')
                check_normalized_packet(args.run, cli, work.resolve(), rows)
            else:
                shared.execute(configuration)
        check_native_rejections(work.resolve(), rows)
    except Rejected as error:
        parser.exit(1, f'FAIL arithmetic family: {error}\n')


if __name__ == '__main__':
    main()
