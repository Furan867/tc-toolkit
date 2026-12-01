"""Report the first native binding result for each net in the RV32IM legacy archive."""

import argparse
from collections import Counter
import csv
from pathlib import Path
import sys

from services import si_archive
from services.si_archive import RunArchive, RunPort
from services.si_native_port_bindings import (
    NativeBindingUnknown,
    NativePortBindings,
    NativePortRole,
)
from services.si_port_bindings import RequestIdentity
from tools.check_si_emission_order import observe_mode


def load_observed_bindings(root: Path, archive: RunArchive) -> NativePortBindings:
    run = observe_mode(archive.source, archive.run_span, archive.records)['indices']
    refresh = observe_mode(archive.source, archive.refresh_span, archive.records)['indices']
    if run != refresh:
        raise si_archive.Rejected('run and refresh annotation orders differ')
    events = dict(archive.events)

    def event(phase: str) -> bytes:
        return si_archive.read_file(root / f'e-{events[phase]}.bin', si_archive.FILE_LIMIT)

    return NativePortBindings.from_observed_order(
        identity=RequestIdentity.from_archive(archive), preorder_return=event('preorder_return'),
        generate_enter=event('generate_enter'), observed_order=run,
    )


def pin_label(port: RunPort, archive: RunArchive) -> str:
    kind = archive.records[port.record_index][0]
    return f'{port.record_index}:{kind}:{port.direction}{port.pin}:U{port.bits}@{port.net}'


def write_report(root: Path, out: Path) -> None:
    archive = si_archive.export_run_archive(root, board='rv32im', request_index=2)
    bindings = load_observed_bindings(root, archive)
    identity = bindings.identity
    all_nets = {port.net for port in archive.ports if port.net > 1}
    family_nets = {port.net for port in archive.ports
                   if port.net > 1 and archive.records[port.record_index][0] in (80, 101)}
    all_counts: Counter[str] = Counter()
    family_counts: Counter[str] = Counter()
    families: Counter[str] = Counter()
    out.mkdir(parents=True, exist_ok=False)
    with (out / 'nets.tsv').open('w', encoding='utf-8', newline='') as output:
        writer = csv.writer(output, delimiter='\t', lineterminator='\n')
        writer.writerow(('net', 'family_relevant', 'result', 'first_cause', 'primary_ports'))
        for net in sorted(all_nets):
            result = bindings.net(net, identity=identity)
            if isinstance(result, NativeBindingUnknown):
                status, cause, ports = result.reason.name, result.reason.value, result.ports
            else:
                status, cause, ports = 'direct', '', (result.driver.port,)
            family = net in family_nets
            all_counts[status] += 1
            if family:
                family_counts[status] += 1
            writer.writerow((net, int(family), status, cause,
                             ' '.join(pin_label(port, archive) for port in ports)))
    with (out / 'actions.tsv').open('w', encoding='utf-8', newline='') as output:
        writer = csv.writer(output, delimiter='\t', lineterminator='\n')
        writer.writerow(('position', 'record', 'kind', 'phase', 'order_evidence',
                         'family', 'pins'))
        actions = (bindings.action(index, identity=identity)
                   for index in range(len(archive.records)))
        for action in sorted(actions, key=lambda item: item.position):
            family = action.family or 'unreviewed'
            if any(role == NativePortRole.UNREVIEWED for _, role in action.pins):
                family = 'unreviewed'
            families[family] += 1
            writer.writerow((action.position, action.record_index, action.kind, action.phase,
                             action.order_evidence, family,
                             ' '.join(f'{pin_label(port, archive)}={role.value}'
                                      for port, role in action.pins)))
    for label, counts in (('related nets', family_counts), ('all connected nets', all_counts),
                          ('actions', families)):
        print(f'{label} ({counts.total()}): {dict(counts.most_common())}')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    try:
        write_report(args.archive, args.out)
    except (OSError, si_archive.Rejected) as error:
        print(f'reject: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
