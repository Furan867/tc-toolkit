"""Port bindings for the observed run and refresh of an approved SI archive."""

from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
import re
import struct
from typing import Literal

from services import si_archive
from services.circuit_graph import COMPONENT, WIRE_VAR, WIRE_WRITE
from services.si_archive import RunArchive, RunPort


STATE_PAIR_NAMES = {13: 'delay_line_bit', 39: 'register_word', 55: 'delay_line_word'}


class PortBindingRejected(si_archive.Rejected):
    """The requested binding is outside the available evidence."""


@dataclass(frozen=True)
class RequestIdentity:
    board: str
    request_index: int
    session_id: str
    pid: int
    exe_sha256: str
    compiler_sha256: str
    source_sha256: str
    generate_sha256: str

    @classmethod
    def from_archive(cls, archive: RunArchive) -> 'RequestIdentity':
        return cls(
            archive.board, archive.request_index, archive.session_id, archive.pid,
            archive.exe_sha256, archive.compiler_sha256, archive.source_sha256,
            archive.generate_sha256,
        )


@dataclass(frozen=True)
class SourceAction:
    record_index: int
    line: int


@dataclass(frozen=True)
class OutputCache:
    slot: int
    run_write: SourceAction
    refresh_load: SourceAction


@dataclass(frozen=True)
class ValueDriver:
    port: RunPort
    run_definition: SourceAction
    refresh_stores: tuple[SourceAction, ...]
    cache: OutputCache | None = None


@dataclass(frozen=True)
class BusDriver:
    port: RunPort
    guard: SourceAction
    or_update: SourceAction
    and_update: SourceAction
    contribution_end: SourceAction
    refresh_stores: tuple[SourceAction, ...]
    cache: OutputCache | None


@dataclass(frozen=True)
class BusSettlement:
    or_init: SourceAction
    and_init: SourceAction
    tail_visits: tuple[RunPort, ...]
    owner: RunPort
    conflict: SourceAction
    halt: SourceAction
    validity: SourceAction


@dataclass(frozen=True)
class ParentOutputAlias:
    port: RunPort
    descendant_drivers: tuple[RunPort, ...]


@dataclass(frozen=True)
class Reader:
    ports: tuple[RunPort, ...]
    run_value_reads: tuple[SourceAction, ...]
    run_validity_reads: tuple[SourceAction, ...]
    refresh_loads: tuple[SourceAction, ...]


@dataclass(frozen=True)
class PassiveInput:
    port: RunPort
    role: Literal['parent', 'probe']


@dataclass(frozen=True)
class ReaderBoundary:
    """Complete for the observed run region, with passive physical pins kept."""

    readers: tuple[Reader, ...]
    passive_inputs: tuple[PassiveInput, ...]
    complete: Literal[True] = field(default=True, init=False)


@dataclass(frozen=True)
class NetBinding:
    identity: RequestIdentity
    net: int
    bits: int
    drivers: tuple[ValueDriver | BusDriver, ...]
    aliases: tuple[ParentOutputAlias, ...]
    boundary: ReaderBoundary
    settlement: BusSettlement | None


@dataclass(frozen=True)
class ConnectedInput:
    port: RunPort
    net: NetBinding
    observed_reader: Reader
    # A guarded contribution publishes a version after its block, even when disabled.
    value_version: SourceAction


@dataclass(frozen=True)
class DisconnectedInput:
    port: RunPort


@dataclass(frozen=True)
class RecordPortBinding:
    identity: RequestIdentity
    record_index: int
    kind: int
    input: ConnectedInput | DisconnectedInput
    output: NetBinding


@dataclass(frozen=True)
class _Descriptor:
    tag: int
    primary: tuple[int, int, int]
    auxiliary_word: int = field(default=0, compare=False)


@dataclass(frozen=True)
class _Statement:
    action: SourceAction
    indent: int
    text: str


@dataclass(frozen=True)
class _Phase:
    comments: dict[int, SourceAction]
    names: dict[int, str]
    indents: dict[int, int]
    late: frozenset[int]
    statements: tuple[_Statement, ...]
    outside: str


_STATE_LOAD = re.compile(r'load\(<U(\d+)>, #SIMULATION_STATE \+ (\d+)\)')
_STATE_STORE = re.compile(r'^store\(#SIMULATION_STATE \+ (\d+), ')
_VALIDITY = re.compile(r'\bzid(\d+)\b')
_ACCUMULATOR = re.compile(r'\band_field_id(\d+)\b')
_FAMILY_NAMES = {80: 'com_cc_input_buffer', 101: 'com_static_indexer'}
_UNREAD_U2_U1_OUTPUTS = {26: (0,), 30: (1,), 44: range(4), 45: range(8), 110: (3,)}
_PROBE_NAMES = {51: 'com_probe_wire_asm', 84: 'com_probe_wire_bit', 85: 'com_probe_wire_word'}
_NO_ALLOC = _Descriptor(0, (1, 256, 1))


def _probe_shape(kind: int, ports: list[RunPort], descriptors: dict[RunPort, _Descriptor]) -> bool:
    pins = {(port.direction, port.pin): port for port in ports}
    expected = {('in', 0), ('in', 1)} if kind == 51 else {('in', 0)}
    if len(ports) != len(expected) or pins.keys() != expected:
        return False
    data = pins['in', 0]
    widths = {51: (32,), 84: (1,), 85: (4, 32)}
    if data.net <= 1 or data.bits not in widths[kind] or descriptors[data].tag not in (0, 1):
        return False
    if kind != 51:
        return True
    config = pins['in', 1]
    return config.net == 1 and config.bits == 0 and descriptors[config] == _NO_ALLOC


def _require(condition: bool, reason: str) -> None:
    if not condition:
        raise PortBindingRejected(reason)


def _descriptors(root: Path, archive: RunArchive) -> dict[RunPort, _Descriptor]:
    seq = dict(archive.events)['generate_enter']
    generate = si_archive.read_file(root / f'e-{seq}.bin', si_archive.FILE_LIMIT)
    _require(si_archive.sha(generate) == archive.generate_sha256,
             'generate_enter identity mismatch')
    return _port_descriptors(generate[si_archive.HEADER.size:], archive.records, archive.ports)


def _port_descriptors(blob: bytes, records: tuple[bytes, ...], ports: tuple[RunPort, ...]
                      ) -> dict[RunPort, _Descriptor]:
    offset = 96 + len(records) * si_archive.STRIDE
    _require(blob[96:offset] == b''.join(records), 'generate_enter record bytes mismatch')
    pins = iter(ports)
    descriptors = {}
    # Both callers validate full block coverage and bounds before reading descriptors.
    while offset < len(blob):
        index, side, state, length = struct.unpack_from('<IBBH', blob, offset)
        _require(state == 0, 'generate_enter port block not captured')
        offset += 12
        for pin in range(length):
            port = next(pins)
            net, extent, variant = struct.unpack_from('<QQB', blob, offset + 8)
            bits, auxiliary_word = struct.unpack_from('<Qh', blob, offset + 0x38)
            _require(port == RunPort(index, 'out' if side else 'in', pin, net, bits),
                     f'generate_enter port mismatch at #{index}:{side}:{pin}')
            descriptors[port] = _Descriptor(blob[offset], (net, extent, variant), auxiliary_word)
            offset += 0x50
    return descriptors


def _phase(archive: RunArchive, mode: Literal['run', 'refresh']) -> _Phase:
    start, stop = archive.run_span if mode == 'run' else archive.refresh_span
    mode_start, mode_stop = si_archive.mode_bounds(archive.source, mode)
    outside = (archive.source[mode_start:start] + b'\n'
               + archive.source[stop:mode_stop]).decode('utf-8')
    first = archive.source.count(b'\n', 0, start) + 1
    comments = {}
    names = {}
    indents = {}
    late = set()
    statements = []
    record = None
    for line, raw in enumerate(archive.source[start:stop].decode('utf-8').split('\n'), first):
        if match := COMPONENT.fullmatch(raw.rstrip('\r')):
            record = int(match[1])
            _require(record < len(archive.records) and record not in comments,
                     f'{mode}:{line} has duplicate or unknown record #{record}')
            _, permanent_id = si_archive.component(archive.records[record])
            _require(permanent_id == int(match[4]),
                     f'{mode}:{line} has wrong permanent ID for #{record}')
            comments[record] = SourceAction(record, line)
            names[record] = match[2]
            indents[record] = len(raw) - len(raw.lstrip())
            if raw.split()[4] == 'LATE':
                late.add(record)
        elif (text := raw.strip()) and not text.startswith('//'):
            if record is None:
                raise PortBindingRejected(f'{mode}:{line} has no record owner')
            statements.append(_Statement(SourceAction(record, line),
                                         len(raw) - len(raw.lstrip()), text))
    _require(comments.keys() == set(range(len(archive.records))),
             f'{mode} lacks a complete observed record order')
    return _Phase(comments, names, indents, frozenset(late), tuple(statements), outside)


def _ancestors(records: tuple[bytes, ...]) -> tuple[frozenset[int], ...]:
    by_id = defaultdict(list)
    for index, raw in enumerate(records):
        _, permanent_id = si_archive.component(raw)
        if permanent_id:
            by_id[permanent_id].append(index)
    parents = []
    for index, raw in enumerate(records):
        parent_id, = struct.unpack_from('<q', raw, 0x10)
        hits = by_id.get(parent_id, [])
        _require(parent_id == 0 or len(hits) == 1,
                 f'unknown parent of #{index}')
        parents.append(hits[0] if hits else None)
    result = []
    for index, parent in enumerate(parents):
        ancestors = set()
        while parent is not None:
            _require(parent != index and parent not in ancestors,
                     f'cyclic parent chain of #{index}')
            ancestors.add(parent)
            parent = parents[parent]
        result.append(frozenset(ancestors))
    return tuple(result)


class PortBindings:
    """Query port evidence for subordinate run templates by request identity.

    Run line numbers order observed actions. The archive omits preorder indices.
    """

    def __init__(self, root: Path, *, board: str, request_index: int):
        archive = si_archive.export_run_archive(root, board=board, request_index=request_index)
        self._identity = RequestIdentity.from_archive(archive)
        self._records = archive.records
        self._kinds = tuple(raw[0] for raw in archive.records)
        self._descriptors = _descriptors(root, archive)
        self._ancestors = _ancestors(archive.records)
        self._run = _phase(archive, 'run')
        self._refresh = _phase(archive, 'refresh')
        self._records_with_statements = {statement.action.record_index
                                         for phase in (self._run, self._refresh)
                                         for statement in phase.statements}
        self._by_net: dict[int, list[RunPort]] = defaultdict(list)
        self._by_record: dict[int, list[RunPort]] = defaultdict(list)
        for port in archive.ports:
            self._by_net[port.net].append(port)
            self._by_record[port.record_index].append(port)
        self._run_lines = {statement.action.line: statement for statement in self._run.statements}
        self._run_mentions: dict[int, list[_Statement]] = defaultdict(list)
        self._refresh_loads: dict[int, list[_Statement]] = defaultdict(list)
        self._refresh_stores: dict[int, list[_Statement]] = defaultdict(list)
        self._run_cache: dict[int, list[_Statement]] = defaultdict(list)
        for statement in self._run.statements:
            ids = (WIRE_VAR.findall(statement.text) + _VALIDITY.findall(statement.text)
                   + _ACCUMULATOR.findall(statement.text))
            for net in set(map(int, ids)):
                self._run_mentions[net].append(statement)
            if '// Output cache' in statement.text:
                self._run_cache[statement.action.record_index].append(statement)
        for statement in self._refresh.statements:
            for slot in {int(match[2]) for match in _STATE_LOAD.finditer(statement.text)}:
                self._refresh_loads[slot].append(statement)
            if match := _STATE_STORE.match(statement.text):
                self._refresh_stores[int(match[1])].append(statement)

    @property
    def identity(self) -> RequestIdentity:
        return self._identity

    def _check_identity(self, identity: RequestIdentity) -> None:
        _require(identity == self._identity, 'port binding request identity mismatch')

    def net(self, net: int, *, identity: RequestIdentity) -> NetBinding:
        self._check_identity(identity)
        try:
            return self._net(net)
        except PortBindingRejected as error:
            raise PortBindingRejected(f'net {net}: {error}') from error

    def record(self, record_index: int, *, identity: RequestIdentity) -> RecordPortBinding:
        self._check_identity(identity)
        try:
            return self._record(record_index)
        except PortBindingRejected as error:
            raise PortBindingRejected(f'record #{record_index}: {error}') from error

    def input(self, port: RunPort, *, identity: RequestIdentity
              ) -> ConnectedInput | DisconnectedInput:
        self._check_identity(identity)
        _require(port.direction == 'in' and port in self._by_record.get(port.record_index, ()),
                 'input pin is not part of the request')
        return self._input(port)

    def configuration_input(self, port: RunPort, *, identity: RequestIdentity) -> None:
        self._check_identity(identity)
        index = port.record_index
        _require(port.direction == 'in' and port.pin in (1, 2)
                 and port in self._by_record.get(index, ()) and self._kinds[index] == 117,
                 'unrecognized static indexer configuration input')
        _require(self._early_kind(index, 'com_static_indexer_config'),
                 f'#{index}: unsupported static indexer configuration phase')
        if port.net == 1:
            _require(port.pin == 2 and port.bits == 0 and self._descriptors[port] == _NO_ALLOC,
                     f'#{index}: unsupported disconnected configuration pin')
            return
        peers = [other for other in self._by_net[port.net] if other != port]
        _require(port.net > 1 and len(peers) == 1 and self._descriptors[port].tag == 0,
                 f'#{index}: configuration net {port.net} is not an exclusive direct pin link')
        source, = peers
        source_kind = self._kinds[source.record_index]
        name = {90: 'com_static_value', 94: 'com_static_eval'}.get(source_kind)
        _require(source.direction == 'out' and source.pin == 1 and port.bits == source.bits
                 and self._descriptors[port] == self._descriptors[source]
                 and name is not None and (source_kind == 90 or port.pin == 1)
                 and self._early_kind(source.record_index, name),
                 f'#{index}: configuration pin {port.pin} has an unsupported shape producer')
        _require(not self._run_mentions[port.net] and not self._refresh_loads[port.net]
                 and not self._refresh_stores[port.net]
                 and not re.search(rf'\b(?:vid|zid|and_field_id){port.net}\b', self._run.outside)
                 and not re.search(rf'#SIMULATION_STATE \+ {port.net}\b', self._refresh.outside),
                 f'#{index}: configuration net {port.net} has runtime accesses')

    def _early_kind(self, index: int, name: str) -> bool:
        return (self._run.names[index] == self._refresh.names[index] == name
                and index not in self._run.late and index not in self._refresh.late
                and self._records[index][0x20] == 0)

    def _input(self, port: RunPort, output: RunPort | None = None
               ) -> ConnectedInput | DisconnectedInput:
        kind = self._kinds[port.record_index]
        if port.net == 1:
            _require(port.bits == 0 and self._descriptors[port] == _Descriptor(0, (1, 256, 1)),
                     'unsupported disconnected input')
            return DisconnectedInput(port)
        net = self.net(port.net, identity=self.identity)
        readers = [reader for reader in net.boundary.readers if port in reader.ports]
        _require(len(readers) == 1 and bool(readers[0].run_value_reads),
                 f'net {net.net} has no observed input read')
        reader = readers[0]
        if output is None and net.settlement is not None:
            first_read = min(action.line for action in reader.run_value_reads
                             + reader.run_validity_reads)
            _require(net.settlement.validity.line < first_read,
                     f'net {net.net} read at line {first_read} before settlement '
                     f'at line {net.settlement.validity.line}')
        return ConnectedInput(port, net, reader,
                              self._input_value_version(kind, net, reader, output))

    def _record(self, record_index: int) -> RecordPortBinding:
        _require(0 <= record_index < len(self._kinds), 'unknown record index')
        kind = self._kinds[record_index]
        _require(kind in _FAMILY_NAMES, f'unsupported record kind {kind}')
        _require(self._run.names[record_index] == self._refresh.names[record_index]
                 == _FAMILY_NAMES[kind] and record_index not in self._run.late,
                 'unsupported observed record action')
        ports = self._by_record[record_index]
        _require([(port.direction, port.pin) for port in ports] == [('in', 0), ('out', 0)],
                 'unsupported input/output shape')
        input_port, output_port = ports
        _require(input_port.net != 1 or kind == 80, 'unsupported disconnected input')
        bound_input = self._input(input_port, output_port)
        output = self.net(output_port.net, identity=self.identity)
        _require(any(driver.port == output_port for driver in output.drivers),
                 f'net {output.net} has no observed value publication by this record')
        return RecordPortBinding(self.identity, record_index, kind, bound_input, output)

    def _input_value_version(self, kind: int, net: NetBinding, reader: Reader,
                             output: RunPort | None) -> SourceAction:
        producer = net.drivers[-1]
        if isinstance(producer, ValueDriver):
            return producer.run_definition
        settlement = net.settlement
        assert settlement is not None
        version = producer.contribution_end
        first_read = min(action.line for action in reader.run_value_reads)
        _require(version.line < first_read,
                 f'net {net.net} value read at line {first_read} before all contributions '
                 f'complete at line {version.line}')
        if first_read < settlement.validity.line:
            _require(output is not None,
                     f'net {net.net} has unsupported value read before settlement at line {first_read}')
            read = self._run_lines[first_read]
            owned = [statement.action for statement in self._run.statements
                     if statement.action.record_index == output.record_index]
            _require(kind == 80 and output.bits == net.bits
                     and owned == [read.action] and not reader.run_validity_reads
                     and read.indent == self._run.indents[output.record_index]
                     and first_read < settlement.conflict.line
                     and read.text == f'var vid{output.net} = U{net.bits} (U{net.bits} vid{net.net})',
                     f'net {net.net} has unsupported value read before settlement at line {first_read}')
        return version

    def _net(self, net: int) -> NetBinding:
        ports = self._by_net.get(net, [])
        _require(net > 1 and bool(ports), 'unknown connected net')
        bits_set = {port.bits for port in ports}
        _require(len(bits_set) == 1 and all(1 <= bits <= 64 for bits in bits_set),
                 'unknown connected net width')
        bits, = bits_set
        descriptors = {self._descriptors[port] for port in ports}
        _require(len(descriptors) == 1, 'incompatible port descriptors')
        descriptor, = descriptors
        _require(descriptor.tag in (0, 1), 'unknown port tag')
        _require(not re.search(rf'\b(?:vid|zid|and_field_id){net}\b', self._run.outside),
                 'wire use outside observed run region')
        _require(not re.search(rf'#SIMULATION_STATE \+ {net}\b', self._refresh.outside),
                 'state access outside observed refresh region')
        outputs = sorted((port for port in ports if port.direction == 'out'),
                         key=lambda port: (self._run.comments[port.record_index].line, port.pin))
        unread_u2_pin = (descriptor.tag == 0 and bits == 2 and len(outputs) == 1
                         and outputs[0].pin in _UNREAD_U2_U1_OUTPUTS.get(
                             self._kinds[outputs[0].record_index], ()))
        definitions = []
        updates = []
        for statement in self._run_mentions[net]:
            if (write := WIRE_WRITE.match(statement.text)) and int(write[1]) == net:
                index = statement.action.record_index
                unread_u2_candidate = (unread_u2_pin and index == outputs[0].record_index
                                       and statement.text.startswith(f'var vid{net} = U1 '))
                if unread_u2_candidate and self._kinds[index] == 110:
                    unread_u2_candidate = (
                        self._early_kind(index, 'com_splitter_bit_4')
                        and statement.indent == self._run.indents[index]
                        and statement.text == f'var vid{net} = U1 (input_{index} >> 3) & 1'
                    )
                if statement.text.startswith(f'var vid{net} = U{bits} ') or unread_u2_candidate:
                    definitions.append(statement)
                elif write[2] == '|=':
                    updates.append(statement)
                else:
                    raise PortBindingRejected(
                        f'unrecognized value write at {statement.action.line}',
                    )
        _require(len(definitions) == 1, 'missing or multiple value definitions')
        definition, = definitions
        if descriptor.tag == 0:
            _require(not updates, 'unexpected bus contribution on direct net')
            _require(not re.search(rf'\b(?:vid|zid|and_field_id){net}\b',
                                   definition.text.split('=', 1)[1]),
                     'direct definition depends on its own net')
            port = self._writer_port(outputs, definition)
            stores = self._driver_stores(net, port)
            drivers: tuple[ValueDriver | BusDriver, ...] = (
                ValueDriver(port, definition.action, stores, self._direct_state_cache(port, definition)),
            )
            settlement = None
            internal = {definition.action}
            ready = definition.action.line
        else:
            drivers, settlement, internal = self._bus(net, bits, outputs, definition, updates)
            ready = settlement.and_init.line
        aliases = self._aliases(outputs, drivers)
        _require({row.action.record_index for row in self._refresh_stores[net]}
                 == {driver.port.record_index for driver in drivers},
                 'refresh publisher set differs from run drivers')
        boundary = self._boundary(net, [port for port in ports if port.direction == 'in'],
                                  internal, ready, settlement)
        if not definition.text.startswith(f'var vid{net} = U{bits} '):
            _require(not boundary.readers and not any(port.direction == 'in' for port in ports),
                     'U2 output carrying U1 has readers')
            _require(len(self._refresh_stores[net]) == 1
                     and self._refresh_stores[net][0].text
                     == f'store(#SIMULATION_STATE + {net}, U1 (value_id{net}))',
                     'U2 output carrying U1 has unknown refresh publication')
        return NetBinding(self.identity, net, bits, drivers, aliases, boundary,
                          settlement)

    @staticmethod
    def _writer_port(outputs: list[RunPort], statement: _Statement) -> RunPort:
        index = statement.action.record_index
        matches = [port for port in outputs if port.record_index == index]
        _require(len(matches) == 1,
                 f'value write has no unique output pin at {statement.action.line}')
        return matches[0]

    def _driver_stores(self, net: int, port: RunPort) -> tuple[SourceAction, ...]:
        stores = tuple(s.action for s in self._refresh_stores[net]
                       if s.action.record_index == port.record_index)
        _require(bool(stores), f'driver #{port.record_index} has no refresh publication')
        return stores

    def _aliases(self, outputs: list[RunPort], drivers: tuple[ValueDriver | BusDriver, ...]
                 ) -> tuple[ParentOutputAlias, ...]:
        driver_ports = tuple(driver.port for driver in drivers)
        aliases = []
        for port in outputs:
            if port in driver_ports:
                continue
            index = port.record_index
            descendants = tuple(driver for driver in driver_ports
                                if index in self._ancestors[driver.record_index])
            _require(self._kinds[index] == 78 and bool(descendants),
                     f'output #{index}:{port.pin} has no proven value or alias role')
            aliases.append(ParentOutputAlias(port, descendants))
        return tuple(aliases)

    def _neighbor(self, statement: _Statement, delta: int, pattern: str,
                  indent: int = 0) -> _Statement:
        line = statement.action.line + delta
        neighbor = self._run_lines.get(line)
        if (neighbor is None or neighbor.action.record_index != statement.action.record_index
                or neighbor.indent != statement.indent + indent
                or re.fullmatch(pattern, neighbor.text) is None):
            raise PortBindingRejected(f'unsupported surrounding statement at run line {line}')
        return neighbor

    def _bus(self, net: int, bits: int, outputs: list[RunPort], definition: _Statement,
             updates: list[_Statement],
             ) -> tuple[tuple[BusDriver, ...], BusSettlement, set[SourceAction]]:
        vid, accum, zid = f'vid{net}', f'and_field_id{net}', f'zid{net}'
        _require(definition.text == f'var {vid} = U{bits} 0' and bool(updates)
                 and definition.indent == self._run.indents[definition.action.record_index],
                 'missing bus initialization or contribution')
        and_init = self._neighbor(definition, 1, rf'var {accum} = ~{vid}')
        conflicts = [s for s in self._run_mentions[net] if s.text == f'if {vid} > {accum} {{']
        _require(len(conflicts) == 1, 'missing or multiple bus settlement actions')
        conflict, = conflicts
        _require(conflict.indent == definition.indent
                 == self._run.indents[conflict.action.record_index],
                 'bus settlement is not at the run record level')
        halt = self._neighbor(conflict, 1, r'halt\(\)', 4)
        self._neighbor(conflict, 2, r'\}')
        validity = self._neighbor(conflict, 3, rf'let {zid} = {vid} >= {accum}')
        owner = self._writer_port(outputs, conflict)
        _require(owner == outputs[-1], 'bus settlement is not at last tagged output visit')
        _require(self._writer_port(outputs, definition) == self._writer_port(outputs, updates[0]),
                 'first bus driver does not initialize accumulator')
        drivers = []
        internal = {definition.action, and_init.action, conflict.action, validity.action}
        previous_end = and_init.action.line
        for update in updates:
            port = self._writer_port(outputs, update)
            guard = self._neighbor(update, -1, r'if \(U1 .+\) != 0 \{', -4)
            rhs = update.text.split('|=', 1)[1].strip()
            _require(rhs.startswith(f'U{bits} '), 'bus contribution width mismatch')
            and_update = self._neighbor(update, 1, rf'{accum} &=\s+{re.escape(rhs)}')
            end = self._neighbor(update, 2, r'\}', -4)
            _require(guard.indent == definition.indent
                     == self._run.indents[port.record_index]
                     and previous_end < guard.action.line < end.action.line < conflict.action.line,
                     f'contribution outside accumulation at line {update.action.line}')
            previous_end = end.action.line
            stores = self._driver_stores(net, port)
            cache = self._cache(port, update, conflict)
            drivers.append(BusDriver(port, guard.action, update.action, and_update.action,
                                     end.action, stores, cache))
            _require(not re.search(rf'\b(?:{vid}|{zid}|{accum})\b', rhs + ' ' + guard.text),
                     'bus contribution reads its own net')
            internal.update((update.action, and_update.action))
        _require(len({driver.port for driver in drivers}) == len(drivers),
                 'multiple contributions by one output pin')
        settlement = BusSettlement(definition.action, and_init.action, tuple(outputs),
                                   owner, conflict.action, halt.action, validity.action)
        return tuple(drivers), settlement, internal

    def _direct_state_cache(self, port: RunPort, definition: _Statement) -> OutputCache | None:
        index = port.record_index
        statements = self._run_cache[index]
        name = STATE_PAIR_NAMES.get(self._kinds[index])
        if name is None:
            _require(not statements, 'unknown direct driver cache timing')
            return None
        _require(self._run.names[index] == f'com_{name}', f'wrong state output kind at #{index}')
        value = f'value_{index}'
        _require(definition.text == f'var vid{port.net} = U{port.bits} {value}',
                 f'state output #{index} does not publish the early value')
        # Only the early record carries the runtime state and refresh-cache offsets.
        state = struct.unpack_from('<Q', self._records[index], 0x58)[0]
        cache = struct.unpack_from('<Q', self._records[index], 0x70)[0]
        _require(state != cache, f'state output #{index} aliases its refresh cache')
        cache_store = rf'store\(#SIMULATION_STATE \+ {cache}, {value}\) // Output cache'
        write = self._neighbor(definition, -1, cache_store)
        _require(statements == [write], f'missing or ambiguous cache at state output #{index}')
        self._neighbor(definition, -2, rf'let {value} = load\(<U{port.bits}>, #SIMULATION_STATE \+ {state}\)')
        return self._output_cache(port, write, cache)

    def _output_cache(self, port: RunPort, write: _Statement, slot: int) -> OutputCache:
        index = port.record_index
        loads = tuple(s.action for s in self._refresh_loads[slot]
                      if s.action.record_index == index
                      and f'load(<U{port.bits}>, #SIMULATION_STATE + {slot})' in s.text)
        _require(len(loads) == 1, f'no unique refresh replay of output #{index} cache')
        return OutputCache(slot, write.action, loads[0])

    def _cache(self, port: RunPort, update: _Statement, conflict: _Statement) -> OutputCache | None:
        index = port.record_index
        statements = self._run_cache[index]
        if self._kinds[index] != 54:
            _require(not statements, f'unknown cache at driver #{index}')
            return None
        _require(len(statements) == 1, f'missing or ambiguous cache at load #{index}')
        write, = statements
        cache_store = rf'store\(#SIMULATION_STATE \+ (\d+), value_{index}\)'
        match = re.fullmatch(cache_store + ' // Output cache', write.text)
        if match is None:
            raise PortBindingRejected(f'unrecognized output cache at load #{index}')
        slot = int(match[1])
        _require(write.indent == update.indent - 4
                 and update.action.line + 2 < write.action.line < conflict.action.line,
                 f'output cache timing differs at load #{index}')
        return self._output_cache(port, write, slot)

    def _boundary(self, net: int, inputs: list[RunPort], internal: set[SourceAction],
                  ready: int, settlement: BusSettlement | None) -> ReaderBoundary:
        pins: dict[int, list[RunPort]] = defaultdict(list)
        for port in inputs:
            pins[port.record_index].append(port)
        reads: dict[int, list[SourceAction]] = defaultdict(list)
        validity_reads: dict[int, list[SourceAction]] = defaultdict(list)
        refresh_reads: dict[int, list[SourceAction]] = defaultdict(list)
        for statement in self._run_mentions[net]:
            action = statement.action
            if action in internal:
                continue
            _require(str(net) not in _ACCUMULATOR.findall(statement.text)
                     and not statement.text.startswith((f'let zid{net} =', f'var zid{net} =')),
                     f'unknown bus state access at {action.line}')
            _require(action.record_index in pins and action.line > ready,
                     f'unbound or unpublished run read at {action.line}')
            if str(net) in WIRE_VAR.findall(statement.text):
                reads[action.record_index].append(action)
            if str(net) in _VALIDITY.findall(statement.text):
                _require(settlement is not None and settlement.validity.line < action.line,
                         f'validity read before settlement at {action.line}')
                validity_reads[action.record_index].append(action)
        for statement in self._refresh_loads[net]:
            action = statement.action
            _require(action.record_index in pins, f'unbound refresh read at {action.line}')
            refresh_reads[action.record_index].append(action)
        readers = []
        passive = []
        for index, ports in pins.items():
            if reads[index] or validity_reads[index] or refresh_reads[index]:
                readers.append(Reader(tuple(ports), tuple(reads[index]),
                                      tuple(validity_reads[index]), tuple(refresh_reads[index])))
                continue
            kind = self._kinds[index]
            if kind == 78 and self._run.names[index] == 'com_custom':
                role = 'parent'
            elif (kind in _PROBE_NAMES and self._early_kind(index, _PROBE_NAMES[kind])
                  and index not in self._records_with_statements
                  and _probe_shape(kind, self._by_record[index], self._descriptors)):
                role = 'probe'
            else:
                raise PortBindingRejected(f'unknown reader boundary at #{index}')
            passive.extend(PassiveInput(port, role) for port in ports)
        return ReaderBoundary(tuple(readers), tuple(passive))


@dataclass(frozen=True)
class SharedBusEvidence:
    owner: RunPort
    contributors: tuple[RunPort, ...]


@dataclass(frozen=True)
class SharedActionEvidence:
    record_index: int
    permanent_id: int
    role: Literal['empty', 'parent_alias', 'parent_tail', 'unknown']
    aliases: tuple[ParentOutputAlias, ...] = ()
    buses: tuple[SharedBusEvidence, ...] = ()
    tagged_alias_pins: frozenset[int] = frozenset()
    diagnostic: str = ''


_CUSTOM = 78
_SWITCH_BIT = 12
_SWITCH_WORD = 25
_LOAD_PORT = 54


@dataclass(frozen=True)
class GuardedDriveEvidence:
    output: RunPort
    enable: RunPort
    data: RunPort | None
    cache_offset: int | None = None


@dataclass(frozen=True)
class GuardedDriveBindings:
    identity: RequestIdentity
    drives: tuple[GuardedDriveEvidence, ...]
    buses: tuple[SharedBusEvidence, ...]


def _switch_drive(kind: int, ports: list[RunPort]) -> GuardedDriveEvidence:
    pins = {(port.direction, port.pin): port for port in ports}
    _require(pins.keys() == {('in', 0), ('in', 1), ('out', 0)},
             'unreviewed switch pins')
    enable, data, output = (pins[key] for key in (('in', 0), ('in', 1), ('out', 0)))
    _require(all(pin.net > 1 for pin in pins.values()) and enable.bits == 1
             and (kind == _SWITCH_BIT and data.bits == output.bits == 1
                  or kind == _SWITCH_WORD and 1 <= data.bits <= 64 and 2 <= output.bits <= 64),
             'unreviewed switch widths')
    return GuardedDriveEvidence(output, enable, data)


def _load_port_drive(raw: bytes, ports: list[RunPort]) -> GuardedDriveEvidence:
    pins = {(port.direction, port.pin): port for port in ports}
    _require(pins.keys() == {('in', 0), ('in', 1), ('in', 2), ('out', 0), ('out', 1)},
             'unreviewed projected load port pins')
    enable, address, unused, output, auxiliary = (pins[key] for key in (
        ('in', 0), ('in', 1), ('in', 2), ('out', 0), ('out', 1)))
    cache_offset, cache_size = struct.unpack_from('<QQ', raw, 0x70)
    _require(enable.net > 1 and address.net > 1 and output.net > 1 and auxiliary.net > 1
             and (enable.bits, address.bits, unused.net, unused.bits, output.bits, auxiliary.bits)
             == (1, 32, 1, 0, 32, 8) and cache_size == 4 and cache_offset > 0,
             'unreviewed projected load port shape')
    return GuardedDriveEvidence(output, enable, None, cache_offset)


def bind_guarded_drives(
    root: Path, archive: RunArchive, order: tuple[int, ...],
) -> GuardedDriveBindings:
    """Bind complete switch-driven buses from native output visits and descriptors."""
    _require((archive.exe_sha256, archive.compiler_sha256)
             == (si_archive.EXE_SHA, si_archive.COMPILER_SHA), 'unreviewed switch build')
    _require(len(order) == len(archive.records) and set(order) == set(range(len(order))),
             'guarded drive binding needs the complete request order')
    descriptors = _descriptors(root, archive)
    ancestry = _ancestors(archive.records)
    ports: dict[int, list[RunPort]] = defaultdict(list)
    for port in archive.ports:
        ports[port.record_index].append(port)
    by_net: dict[int, list[RunPort]] = defaultdict(list)
    drives = {}
    for index in order:
        raw = archive.records[index]
        kind = raw[0]
        if kind in (_SWITCH_BIT, _SWITCH_WORD):
            _require(raw[0x20] == 0, 'unreviewed late switch action')
            drives[index] = _switch_drive(kind, ports[index])
        for port in sorted(ports[index], key=lambda port: port.pin):
            if port.direction == 'out':
                by_net[port.net].append(port)
    switch_nets = {drive.output.net for drive in drives.values()}
    buses = []
    for net in sorted(switch_nets):
        visits = by_net[net]
        descriptor = descriptors[visits[0]]
        _require(descriptor.tag == 1 and all(port.bits == visits[0].bits
                 and descriptors[port] == descriptor for port in visits),
                 f'net {net}: unreviewed switch output descriptor')
        writers = tuple(port for port in visits if archive.records[port.record_index][0] != _CUSTOM)
        for port in visits:
            index = port.record_index
            raw = archive.records[index]
            _require(raw[0x20] == 0, f'net {net}: unreviewed late output visit')
            if raw[0] == _CUSTOM:
                _require(any(index in ancestry[writer.record_index] for writer in writers),
                         f'net {net}: unknown parent output visit #{index}')
                continue
            if raw[0] == _LOAD_PORT and index not in drives:
                drives[index] = _load_port_drive(raw, ports[index])
            _require(index in drives and drives[index].output == port,
                     f'net {net}: unreviewed output visit #{index}:{port.pin}')
        buses.append(SharedBusEvidence(visits[-1], writers))
    return GuardedDriveBindings(RequestIdentity.from_archive(archive),
                                tuple(drives[i] for i in order if i in drives), tuple(buses))


def classify_shared_actions(
    root: Path, archive: RunArchive, order: tuple[int, ...],
    *, late: frozenset[int] = frozenset(),
) -> tuple[SharedActionEvidence, ...]:
    """Use the full request's generation records, descriptors and action order."""
    _require(archive.exe_sha256 == si_archive.EXE_SHA, 'unknown shared action build')
    _require(len(order) == len(archive.records) and set(order) == set(range(len(order))),
             'shared action classification needs the complete request order')
    descriptors = _descriptors(root, archive)
    ancestry = _ancestors(archive.records)
    places = {index: position for position, index in enumerate(order)}
    by_record: dict[int, list[RunPort]] = defaultdict(list)
    by_net: dict[int, list[RunPort]] = defaultdict(list)
    kinds = tuple(raw[0] for raw in archive.records)
    for port in archive.ports:
        by_record[port.record_index].append(port)
        if port.direction == 'out':
            by_net[port.net].append(port)

    def connected(port: RunPort) -> bool:
        return port.net > 1 and 1 <= port.bits <= 64 and descriptors[port].tag in (0, 1)

    def switch_writer(port: RunPort) -> bool:
        index = port.record_index
        kind = kinds[index]
        if index in late or kind not in (_SWITCH_BIT, _SWITCH_WORD):
            return False
        try:
            return (_switch_drive(kind, by_record[index]).output == port
                    and all(connected(p) for p in by_record[index]))
        except PortBindingRejected:
            return False

    result = []
    for index in order:
        kind, permanent_id = si_archive.component(archive.records[index])
        if kind not in (0, _CUSTOM) and kind not in _PROBE_NAMES:
            continue
        ports = by_record[index]
        try:
            _require(index not in late, 'unsupported late shared action')
            if kind == 0:
                _require(permanent_id == 0 and not ports, 'unsupported empty sentinel')
            elif kind in _PROBE_NAMES:
                _require(archive.records[index][0x20] == 0 and _probe_shape(kind, ports, descriptors),
                         'unsupported probe phase or pins')
            aliases = []
            buses = []
            tagged_alias_pins = set()
            if kind == _CUSTOM:
                for port in sorted(ports, key=lambda p: p.pin):
                    descriptor = descriptors[port]
                    if descriptor == _NO_ALLOC and port.bits == 0:
                        continue
                    _require(connected(port), f'unknown descriptor at {port.direction}{port.pin}')
                    if port.direction == 'in':
                        continue
                    peers = sorted(by_net[port.net], key=lambda p: (places[p.record_index], p.pin))
                    _require(all(p.bits == port.bits and descriptors[p] == descriptor for p in peers),
                             f'inconsistent output descriptors on net {port.net}')
                    writers = tuple(p for p in peers if kinds[p.record_index] != _CUSTOM)
                    descendants = tuple(p for p in writers if index in ancestry[p.record_index])
                    _require(bool(descendants), f'no descendant output for pin {port.pin} net {port.net}')
                    aliases.append(ParentOutputAlias(port, descendants))
                    if descriptor.tag == 0:
                        _require(len(writers) == 1, f'unknown direct publishers for net {port.net}')
                    else:
                        tagged_alias_pins.add(port.pin)
                        owner = peers[-1]
                        # Earlier visits only decrement the count, even if the final
                        # publication state cannot be modeled yet.
                        known_bus = (owner.record_index not in late and
                                     all(map(switch_writer, writers)))
                        if known_bus:
                            buses.append(SharedBusEvidence(owner, writers))
                        else:
                            _require(owner != port, f'unknown publication state for tagged net {port.net}')
            if any(bus.owner.record_index == index for bus in buses):
                role = 'parent_tail'
            else:
                role = 'parent_alias' if aliases else 'empty'
            result.append(SharedActionEvidence(index, permanent_id, role, tuple(aliases), tuple(buses),
                                               frozenset(tagged_alias_pins)))
        except PortBindingRejected as error:
            result.append(SharedActionEvidence(index, permanent_id, 'unknown', diagnostic=str(error)))
    return tuple(result)
