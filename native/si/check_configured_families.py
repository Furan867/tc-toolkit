#!python3
"""Verify RV32IM's configuration-pin indexers and static eval publications offline."""

import argparse
from collections import Counter
from dataclasses import replace
from pathlib import Path
from struct import unpack_from
import subprocess
import sys

from check_run_families import (
    CLI_SHA256, FLAGS, LLVM_SHA256, FamilySpec, Rejected, bind_ports,
    build_and_run, emit_candidate, emitted_region, expected_outputs, export_run_archive,
    input_vectors, invoke, observed_order, prepare_families, prepared_text, program,
    read_selection, reference_body, require, sha,
)
from services.si_port_bindings import PortBindings, RequestIdentity


EXPECTED_COUNTS = {94: 3, 117: 13}


def indexer_configuration(row):
    return tuple(port for port in row.inputs if port.pin in (1, 2))


def indexer_evaluate(row, inputs):
    data, _, offset = row.inputs
    output, = row.outputs
    return {output.pin: (inputs[data.pin] >> offset.bits) % (1 << output.bits)}


def indexer_reference(row, body):
    data, _, offset = row.inputs
    output, = row.outputs
    value = f'(U{data.bits} vid{data.net})'
    if offset.bits:
        expression = f'U{output.bits} ({value} >> {offset.bits})'
    else:
        expression = f'U{output.bits} ({value}) << 0'
    expected = [f'var vid{output.net} = U{output.bits} ({expression})']
    require(body == expected, f'#{row.index}: reference body {body!r} != {expected!r}')


def eval_outputs(row):
    return tuple(port for port in row.outputs if port.pin == 0)


def eval_evaluate(row, inputs):
    require(inputs == {0: 0, 1: 0}, f'#{row.index}: unexpected static eval data input')
    value, _ = row.static_eval_fields
    return {0: value}


def eval_reference(row, body):
    output, = eval_outputs(row)
    value, _ = row.static_eval_fields
    require(body == [f'var vid{output.net} = U64 {value}'],
            f'#{row.index}: static eval published the wrong value or pin')


def prepare_record(raw, row):
    require(row.phase == 'early' and raw[0x20] == 0,
            f'#{row.index}: native phase does not match the early action')
    word_size, = unpack_from('<q', raw, 0xe0)
    length, payload = unpack_from('<QQ', raw, 0xa8)
    if row.kind == 117:
        require(length == payload == 0, f'#{row.index}: unexpected saved indexer payload')
        return replace(row, fields=(word_size, length, payload))
    require(word_size == length == 1 and payload != 0,
            f'#{row.index}: unsupported static eval record fields')
    return replace(row, static_eval_fields=(word_size, length))


FAMILIES = {
    94: FamilySpec('com_static_eval', eval_evaluate, eval_reference, eval_outputs,
                   prepare_record=prepare_record),
    117: FamilySpec('com_static_indexer_config', indexer_evaluate, indexer_reference,
                    configuration_inputs=indexer_configuration, prepare_record=prepare_record),
}


def check_negatives(archive, selection, driver, work, cli):
    by_index = {row.index: row for row in selection.records}
    first, second = (by_index[index] for index in (249, 257))
    swapped_offsets = {
        first.index: replace(first, inputs=(*first.inputs[:2], replace(
            second.inputs[2], record_index=first.index))),
        second.index: replace(second, inputs=(*second.inputs[:2], replace(
            first.inputs[2], record_index=second.index))),
    }
    swapped = replace(selection, records=tuple(swapped_offsets.get(row.index, row)
                                               for row in selection.records))
    result = invoke(driver, work / 'swapped-offsets.prepared', prepared_text(archive, swapped))
    require(result.returncode == 0, f'swapped offsets did not emit: {result.stderr.strip()}')
    region, values = emitted_region(result.stdout, swapped)
    differences = set()
    for _, inputs in input_vectors(selection.external):
        nominal = expected_outputs(selection, inputs, FAMILIES)
        changed = expected_outputs(swapped, inputs, FAMILIES)
        differences.update(port.record_index for port, a, b in zip(
            selection.output_ports, nominal, changed, strict=True) if a != b)
    require(differences == set(swapped_offsets), f'incorrect offset witness: {differences}')
    source = program(swapped, region, [f'runv{value}' for value in values], 'runin')
    build_and_run(work, cli, swapped, 'swapped-offsets', source, FAMILIES)

    evaluate = next(row for row in selection.records if row.kind == 94)
    inverted = tuple(replace(port, pin=1 - port.pin) for port in evaluate.outputs)
    reversed_inputs = (first.inputs[0], *(replace(port, pin=3 - port.pin)
                                          for port in first.inputs[1:]))
    cases = (
        ('wrong-phase', replace(first, phase='late'), 'unsupported action phase'),
        ('wrong-indexer-pin', replace(first, inputs=reversed_inputs),
         'unsupported static indexer port roles'),
        ('wrong-eval-pin', replace(evaluate, outputs=inverted),
         'unsupported static eval publication or shape pin'),
    )
    for label, row, diagnostic in cases:
        variant = replace(selection, records=tuple(row if row.index == record.index else record
                                                   for record in selection.records))
        result = invoke(driver, work / f'{label}.prepared', prepared_text(archive, variant))
        require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
                f'{label} did not reject as expected: {result.stderr.strip()}')
        print(f'PASS rejected {label}: {result.stderr.strip()}', flush=True)


def check_probe_boundary(archive, run):
    bindings = PortBindings(run / 'request', board=archive.board, request_index=archive.request_index)
    identity = RequestIdentity.from_archive(archive)
    wire = bindings.net(990, identity=identity)
    require([(driver.port.record_index, driver.port.pin) for driver in wire.drivers] == [(80, 0)]
            and not wire.boundary.readers
            and [(item.port.record_index, item.port.pin, item.role)
                 for item in wire.boundary.passive_inputs] == [(78, 0, 'probe')],
            'whole-request net 990 lost the assembly probe boundary or gained a runtime reader')
    print('PASS net 990: native maker #80 output 0 has only the passive assembly probe #78')


def execute(args):
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    cli = args.cli.resolve()
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 tool digest mismatch')
    run = args.run.resolve()
    archive = export_run_archive(run / 'request', board='rv32im', request_index=2)
    order = observed_order(archive, FAMILIES)
    native = replace(archive, source=b'')
    indices, records = read_selection(native, order, run, FAMILIES, sum(EXPECTED_COUNTS.values()))
    require(Counter(row.kind for row in records) == EXPECTED_COUNTS, 'wrong per-kind record counts')
    records = prepare_families(native, run, records, FAMILIES)
    denied = {}
    bindings = bind_ports(native, run, records, denied, FAMILIES)
    require(not denied, f'whole-request family boundary rejected: {denied}')
    driver = work / 'run_family_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_family_test.cc', '-o', driver], check=True, timeout=90)
    selection, candidate, values = emit_candidate(native, driver, work, records, indices,
                                                  bindings, denied)
    require(not denied, f'family records rejected: {denied}')
    reference = reference_body(archive, order)
    table = ['record\tkind\tphase\tphysical_inputs\tphysical_outputs\treference']
    for row in records:
        FAMILIES[row.kind].check_reference(row, reference[row.index])
        pins = [','.join(f'{p.pin}:{p.net}/U{p.bits}' for p in ports)
                for ports in (row.inputs, row.outputs)]
        table.append('\t'.join([str(row.index), str(row.kind), row.phase, *pins,
                                *reference[row.index]]))
    (work / 'records.tsv').write_text('\n'.join(table) + '\n', encoding='utf-8', newline='\n')
    body = [line for row in selection.records for line in reference[row.index]]
    for lane, region, outputs, prefix in (
            ('candidate', candidate, [f'runv{value}' for value in values], 'runin'),
            ('reference', body, [f'vid{port.net}' for port in selection.output_ports], 'vid')):
        build_and_run(work, cli, selection, lane, program(selection, region, outputs, prefix),
                      FAMILIES)
    check_negatives(native, selection, driver, work, cli)
    check_probe_boundary(archive, run)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('run', 'cli', 'work'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    try:
        execute(parser.parse_args())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL configuration-pin fixture: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
