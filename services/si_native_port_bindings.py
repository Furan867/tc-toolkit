"""Bind local direct nets using native request snapshots and reviewed dispatch rules."""

from collections import defaultdict
from dataclasses import dataclass
from enum import Enum
import struct
from typing import Literal

from services import si_archive
from services.si_archive import RunPort
from services.si_port_bindings import (
    DisconnectedInput,
    ParentOutputAlias,
    PassiveInput,
    PortBindingRejected,
    RequestIdentity,
    _ancestors,
    _Descriptor,
    _port_descriptors,
    _require,
)


OrderEvidence = Literal['captured_index_array', 'observed_region']
Phase = Literal['early', 'late']


class UnknownReason(str, Enum):
    MISSING_NET = 'missing connected net'
    DESCRIPTOR = 'incompatible or unsupported port descriptor'
    TAGGED_NET = 'tagged net requires bus settlement evidence'
    NO_DRIVER = 'no direct driver'
    MULTIPLE_OUTPUTS = 'multiple non-alias output pins'
    UNKNOWN_DRIVER = 'unreviewed driver or alias rule'
    REFRESH_METADATA = 'unreviewed direct refresh metadata'
    UNKNOWN_READER = 'unreviewed reader rule'
    PHASE = 'unsupported action phase'
    ORDER = 'read before direct publication'


@dataclass(frozen=True)
class NativeBindingUnknown:
    identity: RequestIdentity
    net: int
    reason: UnknownReason
    ports: tuple[RunPort, ...]


@dataclass(frozen=True)
class OrderedPort:
    port: RunPort
    position: int
    phase: Phase


@dataclass(frozen=True)
class NativeNetBinding:
    identity: RequestIdentity
    order_evidence: OrderEvidence
    net: int
    bits: int
    descriptor: tuple[int, int, int]
    driver: OrderedPort
    aliases: tuple[ParentOutputAlias, ...]
    # The reviewed direct rules publish/read the principal slot in refresh.
    # Run readers are scoped to the whole native emitter invocation.
    readers: tuple[OrderedPort, ...]
    passive_inputs: tuple[PassiveInput, ...]


@dataclass(frozen=True)
class NativeConnectedInput:
    port: RunPort
    net: NativeNetBinding


@dataclass(frozen=True)
class NativeRecordBinding:
    identity: RequestIdentity
    record_index: int
    kind: int
    input: NativeConnectedInput | DisconnectedInput
    output: NativeNetBinding


_PARENT, _BUFFER, _SLICE = 78, 80, 101
_BIT_AND, _BIT_OR = 4, 7
_PASSIVE_PROBES = (84, 85)
_NO_ALLOC = _Descriptor(0, (1, 256, 1))


def _event(blob: bytes, identity: RequestIdentity, phase: str) -> tuple[int, int, bytes]:
    _require(si_archive.HEADER.size <= len(blob) <= si_archive.FILE_LIMIT,
             f'{phase} invalid event size')
    magic, session, pid, request, tid, seq, stage = si_archive.HEADER.unpack_from(blob)
    session_key = int.from_bytes(bytes.fromhex(si_archive.sha(identity.session_id.encode()))[:8],
                                 'little')
    _require((magic, session, pid, request, stage) == (
        b'TCSTRM04', session_key, identity.pid, identity.request_index,
        si_archive.PHASES.index(phase),
    ) and all((pid, request, tid, seq)), f'{phase} event identity or phase mismatch')
    return tid, seq, blob[si_archive.HEADER.size:]


def _record_key(raw: bytes) -> tuple:
    # The preorder-to-generate deep copy changes payload pointers.
    fields = tuple(struct.unpack_from('<Q', raw, at)[0]
                   for at in (0x10, 0x30, 0x40, 0xa8, 0xe0))
    return si_archive.component(raw), raw[0x20], fields


class NativePortBindings:
    """Use snapshots supplied by the same validated request window.

    This entry accepts the captured native index array. Net results describe only
    reviewed port-mediated actions of the two emitter modes on the fixed build.
    """

    def __init__(self, *, identity: RequestIdentity, preorder_return: bytes,
                 generate_enter: bytes):
        preorder_tid, preorder_seq, preorder = _event(
            preorder_return, identity, 'preorder_return',
        )
        gen_tid, gen_seq, generate = _event(generate_enter, identity, 'generate_enter')
        _require(preorder_tid == gen_tid and preorder_seq < gen_seq,
                 'preorder and generate events do not share a request window')
        self._load_generate(identity, generate_enter, generate)
        count = len(self._records)
        order = si_archive.parse_preorder_order(preorder, record_count=count)
        records, _ = si_archive.records_from(preorder, si_archive.PREORDER_RECORDS_AT,
                                             count, 'preorder')
        _require(tuple(map(_record_key, records)) == tuple(map(_record_key, self._records)),
                 'preorder and generate record identities differ')
        self._set_order(order, 'captured_index_array')

    def _load_generate(self, identity: RequestIdentity, event: bytes, generate: bytes) -> None:
        _require((identity.exe_sha256, identity.compiler_sha256) == (
            si_archive.EXE_SHA, si_archive.COMPILER_SHA,
        ), 'unreviewed native port binding build')
        _require(si_archive.sha(event) == identity.generate_sha256,
                 'generate_enter identity mismatch')
        stats, ports = si_archive._check_ports(generate, export=True)
        _require(not stats['partial'], 'native binding requires complete port bodies')
        _require(struct.unpack_from('<Q', generate, 88)[0] != 0, 'missing generate record table')
        records, _ = si_archive.records_from(generate, 96, stats['records'], 'generate')
        self._identity = identity
        self._records = tuple(records)
        self._kinds = tuple(raw[0] for raw in records)
        self._ancestors = _ancestors(self._records)
        _require(all(self._kinds[parent] == _PARENT for chain in self._ancestors
                     for parent in chain), 'non-custom record in parent chain')
        self._descriptors = _port_descriptors(generate, self._records, ports)
        self._by_net: dict[int, list[RunPort]] = defaultdict(list)
        self._by_record: dict[int, dict[tuple[str, int], RunPort]] = defaultdict(dict)
        for port in ports:
            self._by_net[port.net].append(port)
            self._by_record[port.record_index][port.direction, port.pin] = port

    def _set_order(self, order: tuple[int, ...], evidence: OrderEvidence) -> None:
        _require(len(order) == len(self._records) and set(order) == set(range(len(order))),
                 'action order is not a complete record permutation')
        self._positions = {index: position for position, index in enumerate(order)}
        self._order_evidence = evidence

    @property
    def identity(self) -> RequestIdentity:
        return self._identity

    def _ordered(self, port: RunPort) -> OrderedPort:
        index = port.record_index
        # 0x140226f04 branches on record+0x20 before the LATE annotation path.
        phase: Phase = 'late' if self._records[index][0x20] else 'early'
        return OrderedPort(port, self._positions[index], phase)

    def _reviewed_shape(self, index: int) -> bool:
        pins = self._by_record[index]
        kind = self._kinds[index]
        if kind in (_BIT_AND, _BIT_OR):
            return (pins.keys() == {('in', 0), ('in', 1), ('out', 0)}
                    and all(port.bits == 1 and port.net > 1 for port in pins.values()))
        if kind not in (_BUFFER, _SLICE) or pins.keys() != {('in', 0), ('out', 0)}:
            return False
        source, output = pins['in', 0], pins['out', 0]
        raw = self._records[index]
        output_bits, = struct.unpack_from('<q', raw, 0xe0)
        if not (output.net > 1 and output.net != source.net and output_bits == output.bits):
            return False
        if kind == _SLICE:
            length, payload = struct.unpack_from('<QQ', raw, 0xa8)
            return (length == 1 and payload != 0 and source.net > 1
                    and 1 <= source.bits <= 64 and 1 <= output.bits <= 64)
        if source.net == 1:
            return (source.bits == 0 and self._descriptors[source] == _NO_ALLOC
                    and output.bits in (1, 32))
        same_width = source.bits == output.bits and output.bits in (1, 3, 8, 32)
        widen = source.bits in (1, 3) and output.bits == 32
        return source.net > 1 and (same_width or widen)

    def net(self, net: int, *, identity: RequestIdentity
            ) -> NativeNetBinding | NativeBindingUnknown:
        _require(identity == self.identity, 'port binding request identity mismatch')
        ports = self._by_net.get(net, ())

        def unknown(reason: UnknownReason, related: tuple[RunPort, ...]) -> NativeBindingUnknown:
            return NativeBindingUnknown(identity, net, reason, related)

        if net <= 1 or not ports:
            return unknown(UnknownReason.MISSING_NET, ())
        descriptors = {self._descriptors[port] for port in ports}
        widths = {port.bits for port in ports}
        if len(descriptors) != 1 or len(widths) != 1:
            return unknown(UnknownReason.DESCRIPTOR, tuple(ports))
        descriptor, = descriptors
        bits, = widths
        if descriptor.tag == 1:
            return unknown(UnknownReason.TAGGED_NET, tuple(ports))
        _, extent, variant = descriptor.primary
        if descriptor.tag != 0 or variant != 0 or not 1 <= bits <= 64 or extent < 1:
            return unknown(UnknownReason.DESCRIPTOR, tuple(ports))

        outputs = sorted((port for port in ports if port.direction == 'out'),
                         key=lambda port: (self._positions[port.record_index], port.pin))
        candidates = tuple(port for port in outputs if self._kinds[port.record_index] != _PARENT)
        if not candidates:
            return unknown(UnknownReason.NO_DRIVER, tuple(outputs))
        if len(candidates) > 1:
            return unknown(UnknownReason.MULTIPLE_OUTPUTS, candidates)
        driver_port, = candidates
        driver = self._ordered(driver_port)
        if driver.phase != 'early':
            return unknown(UnknownReason.PHASE, candidates)
        if not self._reviewed_shape(driver_port.record_index):
            return unknown(UnknownReason.UNKNOWN_DRIVER, candidates)
        # The direct refresh branch compares the signed word at port+0x40 to 1.
        if self._descriptors[driver_port].auxiliary_word not in (0, 1):
            return unknown(UnknownReason.REFRESH_METADATA, candidates)
        aliases = []
        for port in outputs:
            if port == driver_port:
                continue
            if self._ordered(port).phase != 'early':
                return unknown(UnknownReason.PHASE, (port,))
            if port.record_index not in self._ancestors[driver_port.record_index]:
                return unknown(UnknownReason.UNKNOWN_DRIVER, (port,))
            aliases.append(ParentOutputAlias(port, candidates))

        readers = []
        passive = []
        for port in ports:
            if port.direction != 'in':
                continue
            action = self._ordered(port)
            if action.phase != 'early':
                return unknown(UnknownReason.PHASE, (port,))
            kind = self._kinds[port.record_index]
            if kind == _PARENT:
                passive.append(PassiveInput(port, 'parent'))
            elif kind in _PASSIVE_PROBES:
                passive.append(PassiveInput(port, 'probe'))
            elif not self._reviewed_shape(port.record_index):
                return unknown(UnknownReason.UNKNOWN_READER, (port,))
            elif action.position <= driver.position:
                return unknown(UnknownReason.ORDER, (driver_port, port))
            else:
                readers.append(action)
        return NativeNetBinding(
            identity, self._order_evidence, net, bits, descriptor.primary, driver,
            tuple(aliases), tuple(readers), tuple(passive),
        )

    def record(self, record_index: int, *, identity: RequestIdentity) -> NativeRecordBinding:
        _require(identity == self.identity, 'port binding request identity mismatch')
        _require(0 <= record_index < len(self._records), 'unknown record index')
        kind = self._kinds[record_index]
        _require(kind in (_BUFFER, _SLICE) and self._reviewed_shape(record_index),
                 f'record #{record_index}: unreviewed family shape')
        pins = self._by_record[record_index]
        source, output = pins['in', 0], pins['out', 0]
        _require(self._ordered(output).phase == 'early',
                 f'record #{record_index}: unsupported action phase')

        def bound_net(pin: RunPort) -> NativeNetBinding:
            result = self.net(pin.net, identity=identity)
            if isinstance(result, NativeBindingUnknown):
                raise PortBindingRejected(f'record #{record_index}: net {pin.net}: '
                                          f'{result.reason.value} {result.ports}')
            return result

        bound_output = bound_net(output)
        _require(bound_output.driver.port == output,
                 f'record #{record_index}: net {output.net} has wrong driver')
        bound_input: NativeConnectedInput | DisconnectedInput
        if source.net == 1:
            bound_input = DisconnectedInput(source)
        else:
            bound_source = bound_net(source)
            _require(any(reader.port == source for reader in bound_source.readers),
                     f'record #{record_index}: net {source.net} lacks a proven input read')
            bound_input = NativeConnectedInput(source, bound_source)
        return NativeRecordBinding(identity, record_index, kind, bound_input, bound_output)
