#!python3
"""Verify the archived RV32IM packing families through the shared run fixture."""

import argparse
from collections import Counter
from dataclasses import replace
from pathlib import Path
import re
import subprocess
import sys

from check_run_families import (
    CLI_SHA256, FLAGS, LLVM_SHA256, Rejected, Selection, bind_ports,
    build_and_run, emit_candidate, emitted_region, export_run_archive, input_vectors, invoke,
    observed_order, prepared_text, program, project, read_selection, reference_body,
    require, sha,
)
from run_packing_cases import (
    EXPECTED_PACKING_COUNTS, FAMILIES, check_packing_reference, expected_packing, wrong_packing,
)


EXPECTED_REJECTIONS = {
    45: 'record #45: net 2064: unrecognized value write at 9394',
}


def packing_witness(row, vectors):
    input_bits = tuple(port.bits for port in row.inputs)
    for name, nets in vectors:
        values = tuple(nets.get(port.net, 0) for port in row.inputs)
        expected = expected_packing(row.kind, input_bits, values)
        wrong = wrong_packing(row.kind, input_bits, values)
        if wrong != expected:
            return name, values, expected, wrong
    raise Rejected(f'#{row.index}: packing negative is indistinguishable')


def check_archived_reference(cli, work, records, reference):
    """Execute every original action in isolation with its actual pin ties."""
    isolated = []
    region = []
    external = {}
    for row in records:
        body = reference[row.index]
        check_packing_reference(row, body)
        offset = 4096 * (row.index + 1)
        inputs = tuple(replace(port, net=port.net + offset) if port.net > 1 else port
                       for port in row.inputs)
        outputs = tuple(replace(port, net=port.net + offset) for port in row.outputs)
        isolated.append(replace(row, inputs=inputs, outputs=outputs))
        for line in body:
            region.append(re.sub(r'\bvid(\d+)\b', lambda match: f'vid{int(match[1]) + offset}', line))
        external.update((port.net, port.bits) for port in inputs if port.net > 1)
    observed = {(row.index, port.pin): False for row in isolated for port in row.outputs}
    selection = Selection(tuple(isolated), external, observed)
    outputs = [f'vid{port.net}' for port in selection.output_ports]
    source = program(selection, region, outputs, 'vid')
    build_and_run(work, cli, selection, 'all-original', source, FAMILIES)
    vectors = tuple((name, dict(zip(external, values, strict=True)))
                    for name, values in input_vectors(external))
    return {row.index: packing_witness(row, vectors) for row in isolated}


def check_isolated_maker(archive, driver, work, cli, row, bindings, reference, denied):
    index = row.index
    external = {port.net: port.bits for port in row.inputs}
    observed = {(index, port.pin): False for port in row.outputs}
    isolated = Selection((row,), dict(sorted(external.items())), observed)
    lanes = [('reference', reference[index], [f'vid{row.outputs[0].net}'], 'vid')]
    if index not in denied:
        isolated = project((row,), {index}, bindings, {})
        result = invoke(driver, work / f'isolated-{index}.prepared', prepared_text(archive, isolated))
        require(result.returncode == 0, f'#{index}: isolated maker graph rejected: {result.stderr.strip()}')
        region, (value,) = emitted_region(result.stdout, isolated)
        lanes.append(('candidate', region, [f'runv{value}'], 'runin'))
    for lane, code, outputs, prefix in lanes:
        source = program(isolated, code, outputs, prefix)
        build_and_run(work, cli, isolated, f'maker-{index}-{lane}', source, FAMILIES)
    vectors = ((name, dict(zip(isolated.external, values, strict=True)))
               for name, values in input_vectors(isolated.external) if len(set(values)) == 4)
    name, pins, (actual,), (wrong,) = packing_witness(row, vectors)
    require(actual == int.from_bytes(bytes(pins), 'little')
            and wrong == int.from_bytes(bytes(pins), 'big'), 'isolated maker byte order mismatch')
    print(f'PASS #{index} {name}: pin bytes {bytes(pins).hex(" ")} -> {actual:#x}; reversed -> {wrong:#x}')


def check_splitter_origins(archive, driver, work, selection, bindings):
    index = 154
    row, = (row for row in selection.records if row.index == index)
    isolated = project((row,), {index}, bindings, {})
    packet = work / 'splitter-154.prepared'
    packet.write_text(prepared_text(archive, isolated), encoding='ascii', newline='\n')
    plain = subprocess.run([driver, packet], capture_output=True, timeout=20)
    require(plain.returncode == 0, f'#{index}: isolated graph rejected: {plain.stderr!r}')
    region, values = emitted_region(plain.stdout.decode('ascii'), isolated)
    require(isolated.external == {1613: 8} and region[0] == 'let runv0 = U8 (runin1613)'
            and values == list(range(1, 9)), f'#{index}: wrong external read or output mapping')

    origins = work / 'splitter-154.origins'
    reported = subprocess.run([driver, packet, '--origins', origins], capture_output=True,
                              timeout=20)
    require(reported.returncode == 0 and reported.stdout == plain.stdout,
            f'#{index}: origin report changed the emitted region: {reported.stderr!r}')
    expected = ''.join(f'{value} {index}\n' for value in range(9)).encode('ascii')
    require(origins.read_bytes() == expected, f'#{index}: incorrect definition origins or order')
    print(f'PASS #{index}: original-order origins include the external read and all eight outputs')


def check_bad_shape(archive, driver, work, selection, bindings):
    for kind in sorted({row.kind for row in selection.records}):
        row = next(record for record in selection.records if record.kind == kind)
        isolated = project((row,), {row.index}, bindings, {})
        first, *rest = row.outputs
        invalid_bits = 2 if first.bits == 1 else first.bits - 1
        malformed = replace(row, outputs=(replace(first, bits=invalid_bits), *rest))
        packet = prepared_text(archive, replace(isolated, records=(malformed,)))
        result = invoke(driver, work / f'bad-width-{kind}.prepared', packet)
        diagnostic = f'unsupported packing widths at record {row.index}'
        require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
                f'#{row.index}: changed output width not rejected: {result.stderr.strip()}')
        print(f'PASS rejected kind {kind}: {diagnostic}')


def check_narrow_splitter_boundary(archive, driver, work, selection, bindings):
    row, = (record for record in selection.records if record.index == 413)
    isolated = project((row,), {row.index}, bindings, {})
    port = row.outputs[3]
    key = (port.record_index, port.pin)
    require(port.bits == 2 and isolated.outside_readers[key] is False,
            'splitter fourth pin must be U2 with an empty reader boundary')
    outside = replace(isolated, outside_readers={**isolated.outside_readers, key: True})
    result = invoke(driver, work / 'splitter-413-outside-reader.prepared',
                    prepared_text(archive, outside))
    diagnostic = 'U2 splitter output requires a direct net with a proven empty reader boundary'
    require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
            f'#{row.index}: outside reader was not rejected: {result.stderr.strip()}')
    print(f'PASS rejected #{row.index}: {diagnostic}')


def write_numerics(path, records, denied, witnesses):
    lines = ['record\tkind\tgraph\treason\tvector\tin_by_pin\toriginal_o2\twrong_rule']
    for row in sorted(records, key=lambda record: record.index):
        vector, *groups = witnesses[row.index]
        values = [' '.join(f'{value:#x}' for value in group) for group in groups]
        reason = denied.get(row.index, '')
        status = 'rejected' if reason else 'emitted'
        lines.append('\t'.join((str(row.index), str(row.kind), status, reason, vector, *values)))
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8', newline='\n')


def execute(args):
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    cli = args.cli.resolve()
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: fixed simplexc/O2 tool digest mismatch')
    run = args.run.resolve()
    archive = export_run_archive(run / 'request', board='rv32im', request_index=2)
    order = observed_order(archive, FAMILIES)
    candidate_archive = replace(archive, source=b'')
    indices, records = read_selection(candidate_archive, order, run, FAMILIES,
                                      sum(EXPECTED_PACKING_COUNTS.values()))
    denied = {}
    require(Counter(row.kind for row in records) == EXPECTED_PACKING_COUNTS,
            'archived packing kind coverage changed')
    bindings = bind_ports(candidate_archive, run, records, denied, FAMILIES)
    driver = work / 'run_family_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_family_test.cc', '-o', driver], check=True, timeout=60)
    selection, candidate, values = emit_candidate(candidate_archive, driver, work, records,
                                                  indices, bindings, denied)
    reference = reference_body(archive, order)
    witnesses = check_archived_reference(cli, work, records, reference)
    write_numerics(work / 'records.tsv', records, denied, witnesses)
    for index, reason in sorted(denied.items()):
        print(f'REJECT #{index}: {reason}')
    require(denied == EXPECTED_REJECTIONS, 'archived packing admissions changed; see records.tsv')
    body = [line for row in selection.records for line in reference[row.index]]
    for lane, region, outputs, prefix in (
            ('candidate', candidate, [f'runv{value}' for value in values], 'runin'),
            ('reference', body, [f'vid{port.net}' for port in selection.output_ports], 'vid')):
        build_and_run(work, cli, selection, lane, program(selection, region, outputs, prefix), FAMILIES)
    for index in (66, 80):
        row = next(record for record in records if record.index == index)
        check_isolated_maker(candidate_archive, driver, work, cli, row, bindings, reference, denied)
    check_bad_shape(candidate_archive, driver, work, selection, bindings)
    check_narrow_splitter_boundary(candidate_archive, driver, work, selection, bindings)
    check_splitter_origins(candidate_archive, driver, work, selection, bindings)
    print(f'PASS packing: requested={len(indices)} executed={len(selection.records)} rejected={len(denied)}')
    if args.require_complete and denied:
        raise Rejected(f'{len(denied)} selected records cannot be emitted')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('run', 'cli', 'work'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    parser.add_argument('--require-complete', action='store_true')
    try:
        execute(parser.parse_args())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'FAIL packing fixture: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
