#!python3
"""Reassemble the four reviewed RV32IM projections at their archived run positions."""

import argparse
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import re
import subprocess
import sys

from check_rv32im_archive import check_candidate, require
from services.circuit_graph import COMPONENT
from services.si_archive import RunArchive, export_run_archive, sha
from services.si_port_bindings import ConnectedInput, PortBindings, SourceAction, ValueDriver


# Digests pair the reviewed prepared requests with the reviewed emissions.
FAMILIES = {
    'slice-buffer': (221,
                     '1ed7d2293fb8eef366e3a8c35d5fc68513956f544c85cd7415c89ba7bb7ca929',
                     '03c98e267ceb362c1902dde8593c0c40b3233a9c47a6455cac76b38e6360cc4f'),
    'constants': (67,
                  '4a4284d3dbb92e9da4edcbfec4642c66ff9a619416ae9596ab4af2523d54cc5f',
                  '2b8ce89ffa3a31a3a94b7a36e748e7e39c9fe7185308d27fc5495f2d49c09ae6'),
    'pure': (145,
             '7c91b8432e476f3310c5a5b9d5e274ba807673f00d5038c736f058cf3b7a08df',
             'f5cebf76f41655ba53e6d84a3662fc7b7327bc4492dd5f9ccb245c6260a77f06'),
    'packing': (45,
                'dc536e122ce185688cd5c363c03ffc96d5abcb9a388482016839e47cb1931a9a',
                '705b8854445ed7c5e9cd06dee1643c2b8a5f877658127a0def9bd7918cf1869e'),
}
DEFINITION = re.compile(r'let runv(\d+) = (.+)')
OPERAND = re.compile(r'\brun(v|in)(\d+)\b')
PUBLICATION = re.compile(rb'\s*var vid(\d+) = .+')
LOCAL = re.compile(rb'\s*let [a-zA-Z0-9_]+ = .+')
EFFECT = re.compile(rb'\b(?:halt|store|load_port|if)\b')
NEXT_PC = (210, 2902)


@dataclass
class Projection:
    definitions: dict[int, dict[int, str]]
    outputs: dict[int, dict[int, int]]


def parse_projection(emission, origins):
    definitions = {}
    outputs = defaultdict(dict)
    for line in emission.decode('ascii').splitlines():
        if line.startswith('RESULT '):
            record, pin, value = map(int, line.split()[1:])
            require(pin not in outputs[record], f'#{record}: duplicate RESULT pin {pin}')
            outputs[record][pin] = value
        else:
            match = DEFINITION.fullmatch(line)
            require(match is not None, f'unexpected fixture emission: {line}')
            value = int(match[1])
            require(value not in definitions, f'duplicate definition runv{value}')
            definitions[value] = match[2]
    owners = {}
    for line in origins.decode('ascii').splitlines():
        value, record = map(int, line.split())
        require(value not in owners and record in outputs, f'invalid origin: {line}')
        owners[value] = record
    require(list(owners) == list(definitions), 'origins must cover every definition in emitted order')
    require(all(owners.get(value) == record for record, pins in outputs.items()
                for value in pins.values()), 'RESULT value does not belong to its producer')
    by_record = defaultdict(dict)
    for value, expr in definitions.items():
        by_record[owners[value]][value] = expr
    return Projection(dict(by_record), dict(outputs))


def emit_projection(name, packet, archive, driver, work):
    count, packet_sha, emission_sha = FAMILIES[name]
    data = packet.read_bytes().replace(b'\r\n', b'\n')
    header = ('identity', archive.exe_sha256, archive.board, archive.session_id,
              str(archive.pid), str(archive.request_index), archive.source_sha256)
    lines = data.decode('ascii').splitlines()
    require(len(lines) >= 2 and tuple(lines[1].split()) == header,
            f'{name}: prepared request identity mismatch')
    require(sha(data) == packet_sha, f'{name}: unreviewed prepared request {packet}')
    snapshot = work / f'{name}.prepared'
    # All four digest-pinned requests predate these two empty sections.
    marker = b'\nsaved_constants '
    require(data.count(marker) == 1, f'{name}: missing legacy packet boundary')
    snapshot.write_bytes(data.replace(
        marker, b'\nconfigured_static_indexers 0\nstatic_evals 0' + marker, 1))
    origins = work / f'{name}.origins'
    result = subprocess.run([driver, snapshot, '--origins', origins], capture_output=True,
                            timeout=20)
    require(result.returncode == 0, f'{name}: fixture rejected {snapshot}: {result.stderr!r}')
    emission = result.stdout.replace(b'\r\n', b'\n')
    require(sha(emission) == emission_sha, f'{name}: fixture emission differs from reviewed output')
    (work / f'{name}.native').write_bytes(emission)
    projection = parse_projection(emission, origins.read_bytes())
    require(len(projection.outputs) == count, f'{name}: reviewed record count changed')
    return projection


def run_chunks(archive):
    chunks = {None: []}
    record = None
    for line in archive.source[slice(*archive.run_span)].splitlines(keepends=True):
        if match := COMPONENT.fullmatch(line.decode('utf-8').rstrip('\r\n')):
            record = int(match[1])
            require(record not in chunks, f'duplicate run record #{record}')
            chunks[record] = []
        chunks[record].append(line)
    require(len(chunks) - 1 == len(archive.records), 'incomplete original run record coverage')
    return chunks


def render_projection(name: str, projection: Projection, chunks: dict,
                      archive: RunArchive, bindings: PortBindings):
    ports = {(p.record_index, p.pin): p for p in archive.ports if p.direction == 'out'}
    inputs = defaultdict(list)
    for port in archive.ports:
        if port.direction == 'in':
            inputs[port.record_index, port.net].append(port)
    position = {record: order for order, record in enumerate(chunks)}
    publications = {}
    for record, pins in projection.outputs.items():
        actual = {int(match[1]) for line in chunks[record][1:]
                  if (match := PUBLICATION.fullmatch(line.rstrip(b'\r\n')))}
        expected = set()
        for pin, value in pins.items():
            port = ports.get((record, pin))
            require(port is not None, f'#{record} pin {pin}: absent original output')
            net = bindings.net(port.net, identity=bindings.identity)
            require(net.settlement is None and len(net.drivers) == 1
                    and isinstance(net.drivers[0], ValueDriver) and net.drivers[0].port == port,
                    f'#{record} pin {pin}: missing original producer output for net {port.net}')
            require(value not in publications and port.net not in expected,
                    f'#{record} pin {pin}: ambiguous publication of net {port.net}')
            publications[value] = net.drivers[0].run_definition, port.net
            expected.add(port.net)
        require(expected == actual, f'#{record}: published nets {expected} differ from {actual}')

    reads = set()
    input_versions: dict[tuple[int, int], SourceAction] = {}
    external_reads: dict[int, tuple[int, int, str]] = {}
    rendered = {}
    for record, expressions in projection.definitions.items():
        statements = []
        signatures = {}
        locals_ = {}

        def read(net, expected=None):
            key = record, net
            if key not in input_versions:
                candidates = inputs[key]
                require(candidates, f'#{record}: unbound cross-region read of net {net}')
                versions = set()
                for port in candidates:
                    if archive.records[record][0] == 80:
                        bound = bindings.record(record, identity=bindings.identity).input
                    else:
                        bound = bindings.input(port, identity=bindings.identity)
                    require(isinstance(bound, ConnectedInput) and bound.port == port,
                            f'#{record}: unbound cross-region read of net {net}')
                    versions.add(bound.value_version)
                require(len(versions) == 1, f'#{record}: ambiguous input version of net {net}')
                input_versions[key], = versions
            version = input_versions[key]
            require(position[version.record_index] < position[record]
                    and (expected is None or version == expected),
                    f'#{record}: wrong input version of net {net}: {version}')
            reads.add((version.record_index, net, record, version.line))
            return f'vid{net}'

        def operand(match, signature=False):
            number = int(match[2])
            if match[1] == 'in':
                return read(number)
            if number in locals_:
                return signatures[number] if signature else locals_[number]
            if number in publications:
                version, net = publications[number]
                return read(net, version)
            if number in external_reads:
                reader, net, expression = external_reads[number]
                version = input_versions[reader, net]
                return expression.replace(f'runin{net}', read(net, version))
            require(False, f'#{record}: unbound cross-region read of runv{number}')

        for value, expression in expressions.items():
            generated = OPERAND.sub(operand, expression)
            signatures[value] = OPERAND.sub(lambda match: operand(match, True), expression)
            local = f'{name.replace("-", "")}v{value}'
            locals_[value] = local
            if external := re.fullmatch(r'U\d+ \(runin(\d+)\)', expression):
                external_reads[value] = record, int(external[1]), expression
            statements.append(f'let {local} = {generated}')
        published = {}
        for value in projection.outputs[record].values():
            _, net = publications[value]
            published[net] = signatures[value]
            statements.append(f'var vid{net} = {locals_[value]}')
        rendered[record] = statements, published
    return rendered, reads


def assemble(archive, bindings, projections):
    chunks = run_chunks(archive)
    chosen = {}
    overlaps = []
    reads = set()
    for name, projection in projections.items():
        rendered, lane_reads = render_projection(name, projection, chunks, archive, bindings)
        reads.update(lane_reads)
        for record, (statements, outputs) in rendered.items():
            if record in chosen:
                winner, _, published = chosen[record]
                require(outputs == published, f'#{record}: overlapping producers differ')
                overlaps.append((record, winner, name))
            else:
                chosen[record] = name, statements, outputs
    require(len(chosen) == 464 and len(overlaps) == 14, 'reviewed record union changed')
    witnesses = sorted(read for read in reads if read[:2] == (290, 2189))
    require(any(read[2] == 304 for read in witnesses), 'missing #290/net 2189 to #304 binding')
    mutant = chunks.copy()
    for record, (_, statements, _) in chosen.items():
        comment, *body = chunks[record]
        lines = [line for line in body if line.strip()]
        require(lines and all(not EFFECT.search(line) and (
            PUBLICATION.fullmatch(line.rstrip(b'\r\n')) or LOCAL.fullmatch(line.rstrip(b'\r\n'))
        ) for line in lines), f'#{record}: original body has unsupported statements')
        first = lines[0]
        indent = first[:len(first) - len(first.lstrip())]
        eol = first[len(first.rstrip(b'\r\n')):]
        tail = body[body.index(lines[-1]) + 1:]
        chunks[record] = [comment, *(indent + line.encode('ascii') + eol for line in statements),
                          *tail]
        mutant[record] = chunks[record]
        if record == NEXT_PC[0]:
            prefix = f'var vid{NEXT_PC[1]} = '
            require(sum(line.startswith(prefix) for line in statements) == 1,
                    'missing unique #210 next-PC publication')
            mutant[record] = [indent + (prefix + 'U32 0').encode('ascii') + eol
                              if line.startswith(indent + prefix.encode('ascii')) else line
                              for line in chunks[record]]
    before, after = archive.run_span
    sources = tuple(archive.source[:before]
                    + b''.join(line for body in lane.values() for line in body)
                    + archive.source[after:] for lane in (chunks, mutant))
    for source in sources:
        check_candidate(archive.source, archive.run_span, source)
    require(sources[0] != sources[1], 'missing next-PC mutant')
    return sources[0], sources[1], {
        'archive_sha256': archive.source_sha256,
        'record_owners': {record: owner for record, (owner, _, _) in chosen.items()},
        'retained_records': len(archive.records) - len(chosen),
        'overlaps': sorted(overlaps),
        'input_versions': sorted(reads),
        'net_2189': witnesses,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('archive', 'driver', 'work', *FAMILIES):
        parser.add_argument(f'--{name}', type=Path, required=True)
    try:
        args = parser.parse_args()
        archive_path = args.archive.resolve()
        work = args.work.resolve()
        require(not work.is_relative_to(archive_path.parent), 'work must be outside the archive assets')
        archive = export_run_archive(archive_path, board='rv32im', request_index=2)
        bindings = PortBindings(archive_path, board=archive.board, request_index=archive.request_index)
        work.mkdir(parents=True, exist_ok=False)
        projections = {name: emit_projection(name, getattr(args, name.replace('-', '_')).resolve(),
                                             archive, args.driver.resolve(), work)
                       for name in FAMILIES}
        candidate, mutant, evidence = assemble(archive, bindings, projections)
        (work / 'candidate.si').write_bytes(candidate)
        (work / 'wrong-next-pc.si').write_bytes(mutant)
        (work / 'composition.json').write_text(json.dumps(evidence, indent=2) + '\n', encoding='utf-8')
        print(f'PASS 464 record owners, 14 overlaps, 228 retained; #290/net 2189: {evidence["net_2189"]}')
    except (OSError, ValueError, KeyError, IndexError, RuntimeError, subprocess.SubprocessError) as exc:
        print(f'FAIL RV32IM composition: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
