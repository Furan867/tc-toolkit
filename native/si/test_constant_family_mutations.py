#!python3
"""Mutate bound RV32IM constants and check the shared O2 whole-page oracle."""

import argparse
from dataclasses import replace
from pathlib import Path

from check_constant_families import EXPECTED_COUNTS, FAMILIES, require
from check_run_families import (
    bind_ports, build_and_run, emitted_region, expected_outputs, invoke, observed_order,
    prepare_families, prepared_text, program, project, read_selection,
)
from services.si_archive import Rejected, export_run_archive


def set_value(selection, values):
    return replace(selection, records=tuple(
        replace(row, saved_constant=replace(row.saved_constant, setting=values[row.index]))
        if row.index in values else row for row in selection.records
    ))


def check_mutations(run_dir, work, cli, driver):
    archive = export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    order = observed_order(archive, FAMILIES)
    archive = replace(archive, source=b'')
    indices, records = read_selection(archive, order, run_dir, EXPECTED_COUNTS,
                                      sum(EXPECTED_COUNTS.values()))
    records = prepare_families(archive, run_dir, records, FAMILIES)
    denied = {}
    bindings = bind_ports(archive, run_dir, records, denied, FAMILIES)
    selection = project(records, indices, bindings, denied)
    require(not denied and not selection.external, f'unexpected constant projection: {denied}')
    actual_counts = {kind: sum(row.kind == kind for row in selection.records)
                     for kind in EXPECTED_COUNTS}
    require(actual_counts == EXPECTED_COUNTS, f'unexpected constant kind counts: {actual_counts}')

    static = next(row for row in selection.records if row.index == 248)
    wrong_static = set_value(selection, {static.index: static.saved_constant.setting + 1})
    error = invoke(driver, work / 'wrong-static-shape.prepared', prepared_text(archive, wrong_static))
    require(error.returncode and not error.stdout and
            'unsupported static value publication or shape pin' in error.stderr,
            f'invalid static value binding did not reject: {error.stderr}')
    print(f'PASS #248 rejects parent override that contradicts shape pin: {error.stderr.strip()}')

    first, second = (next(row for row in selection.records if row.index == index)
                     for index in (230, 231))
    swapped = set_value(selection, {first.index: second.saved_constant.setting,
                                    second.index: first.saved_constant.setting})
    before = expected_outputs(selection, [], FAMILIES)
    after = expected_outputs(swapped, [], FAMILIES)
    changed = {port.record_index for port, a, b in zip(selection.output_ports, before, after,
                                                      strict=True) if a != b}
    require(changed == {230, 231}, f'unexpected swapped values: {changed}')
    result = invoke(driver, work / 'swapped-constants.prepared', prepared_text(archive, swapped))
    require(result.returncode == 0, f'swapped bindings rejected: {result.stderr.strip()}')
    region, values = emitted_region(result.stdout, swapped)
    outputs = [f'runv{value}' for value in values]
    source = program(swapped, region, outputs, 'runin')
    try:
        build_and_run(work, cli, selection, 'swapped-constants-baseline', source, FAMILIES)
    except Rejected as error:
        require(any(f'#{index} pin 0:' in str(error) for index in changed),
                f'wrong baseline failure after swapping settings: {error}')
        print(f'PASS original numerical oracle detects swapped settings: {error}')
    else:
        raise Rejected('swapped settings passed the original numerical oracle')
    build_and_run(work, cli, swapped, 'swapped-constants', source, FAMILIES)
    print(f'PASS swapped settings changed exactly {sorted(changed)}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('run', 'work', 'cli', 'driver'):
        parser.add_argument(f'--{name}', type=Path, required=True)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    check_mutations(args.run.resolve(), work, args.cli.resolve(), args.driver.resolve())


if __name__ == '__main__':
    main()
