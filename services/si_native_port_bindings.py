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
    CONFIGURATION = 'configuration pin requires generation-time evidence'
    PUBLICATION_WIDTH = 'publication width differs from the physical port'
    REFRESH_METADATA = 'unreviewed direct refresh metadata'
    UNKNOWN_READER = 'unreviewed reader rule'
    PHASE = 'unsupported action phase'
    ORDER = 'read before direct publication'


class NativePortRole(str, Enum):
    READ = 'read'
    WRITE = 'write'
    NARROW_WRITE = 'narrow_write'
    SWITCH_CONTRIBUTION = 'switch_contribution'
    PARENT_INPUT = 'parent_input'
    PARENT_ALIAS = 'parent_alias'
    PROBE_INPUT = 'probe_input'
    CONFIGURATION = 'configuration'
    DISCONNECTED = 'disconnected'
    UNREVIEWED = 'unreviewed'


@dataclass(frozen=True)
class NativeActionRoles:
    identity: RequestIdentity
    order_evidence: OrderEvidence
    record_index: int
    kind: int
    position: int
    phase: Phase
    family: str | None
    pins: tuple[tuple[RunPort, NativePortRole], ...]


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
    # A reader may be guarded. These are potential reads of the principal slot
    # within the native emitter invocation.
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


_PARENT, _BUFFER, _SLICE, _CONFIGURED_SLICE = 78, 80, 101, 117
_BIT_PROBE, _WORD_PROBE, _ASSEMBLY_PROBE = 84, 85, 51
_CONSTANT, _STATIC_VALUE = 46, 90
_EQUAL, _ADD, _MUX = 26, 30, 42
_DECODER_2, _DECODER_3, _SPLITTER_BIT_4 = 44, 45, 110
_BIT_SWITCH, _WORD_SWITCH = 12, 25
_NO_ALLOC = _Descriptor(0, (1, 256, 1))

# Arity and physical widths of the reviewed fixed-width logic and arithmetic forms.
_PURE_WIDTHS = {
    1: (0, (1,)), 2: (0, (1,)), 3: (1, (1,)), 4: (2, (1,)),
    7: (2, (1,)), 8: (3, (1,)), 9: (2, (1,)), 10: (2, (1,)),
    18: (1, (32,)), 19: (2, (32,)), 20: (2, (7, 32)), 23: (2, (32,)),
    29: (1, (32,)), 31: (2, (64,)), 32: (2, (32,)), 34: (2, (32,)),
    37: (2, (32,)), 108: (2, (32,)),
}
_MAKERS = {16: (8, 1), 97: (4, 8), 98: (8, 8), 111: (2, 1)}
_SPLITTERS = {17: (8, 1), 47: (2, 32), 99: (4, 8), 109: (2, 1), _SPLITTER_BIT_4: (4, 1)}
_CONCATENATORS = {114: 2, 115: 4, 116: 8}
_COMPARISON_INPUTS = {
    _EQUAL: ((4, 4), (7, 7), (32, 32), (0, 32), (32, 0)),
    27: ((32, 32),),
    28: ((32, 32),),
}
_WORD_MUX_INPUTS = ((1, 32, 32), (1, 0, 32), (1, 64, 32), (1, 32, 5))
_SPLITTER_CONVERSIONS = {99: (0,), 109: (3,), _SPLITTER_BIT_4: (3, 32)}
_U1_OUTPUT_KINDS = frozenset((_EQUAL, _ADD, _DECODER_2, _DECODER_3, _SPLITTER_BIT_4))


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
        preorder = self._load_window(identity, preorder_return, generate_enter)
        order = si_archive.parse_preorder_order(preorder, record_count=len(self._records))
        self._check_preorder_records(preorder)
        self._set_order(order, 'captured_index_array')

    @classmethod
    def from_observed_order(cls, *, identity: RequestIdentity, preorder_return: bytes,
                            generate_enter: bytes, observed_order: tuple[int, ...]
                            ) -> 'NativePortBindings':
        """Bind legacy events with a caller-supplied observation of the full order."""
        bindings = cls.__new__(cls)
        preorder = bindings._load_window(identity, preorder_return, generate_enter)
        end = bindings._check_preorder_records(preorder)
        _require(end == len(preorder), 'observed order requires a legacy preorder snapshot')
        bindings._set_order(observed_order, 'observed_region')
        return bindings

    def _load_window(self, identity: RequestIdentity, preorder_return: bytes,
                     generate_enter: bytes) -> bytes:
        preorder_tid, preorder_seq, preorder = _event(
            preorder_return, identity, 'preorder_return',
        )
        gen_tid, gen_seq, generate = _event(generate_enter, identity, 'generate_enter')
        _require(preorder_tid == gen_tid and preorder_seq < gen_seq,
                 'preorder and generate events do not share a request window')
        self._load_generate(identity, generate_enter, generate)
        return preorder

    def _check_preorder_records(self, preorder: bytes) -> int:
        count = len(self._records)
        _require(len(preorder) >= si_archive.PREORDER_RECORDS_AT,
                 'incomplete preorder snapshot header')
        length, payload = struct.unpack_from('<QQ', preorder, si_archive.PREORDER_OUT_AT)
        index_count, index_payload = struct.unpack_from(
            '<QQ', preorder, si_archive.PREORDER_OUT_AT + 0x80,
        )
        _require(length == index_count == count and (not count or bool(payload and index_payload)),
                 'preorder tables disagree with generate record count')
        records, end = si_archive.records_from(preorder, si_archive.PREORDER_RECORDS_AT,
                                                count, 'preorder')
        _require(tuple(map(_record_key, records)) == tuple(map(_record_key, self._records)),
                 'preorder and generate record identities differ')
        return end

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
        _require(len(order) == len(self._records)
                 and all(type(index) is int for index in order)
                 and set(order) == set(range(len(order))),
                 'action order is not a complete record permutation')
        self._positions = {index: position for position, index in enumerate(order)}
        self._order_evidence = evidence
        self._actions = tuple(self._classify_action(index) for index in range(len(order)))
        self._roles = {port: role for action in self._actions for port, role in action.pins}

    @property
    def identity(self) -> RequestIdentity:
        return self._identity

    def _phase(self, index: int) -> Phase:
        # 0x140226f04 branches on record+0x20 before the LATE annotation path.
        return 'late' if self._records[index][0x20] else 'early'

    def _ordered(self, port: RunPort) -> OrderedPort:
        index = port.record_index
        return OrderedPort(port, self._positions[index], self._phase(index))

    def _connected(self, port: RunPort) -> bool:
        descriptor = self._descriptors[port]
        _, extent, variant = descriptor.primary
        return (port.net > 1 and 1 <= port.bits <= 64 and extent > 0
                and (descriptor.tag, variant) in ((0, 0), (1, 1)))

    def _disconnected(self, port: RunPort) -> bool:
        return port.bits == 0 and self._descriptors[port] == _NO_ALLOC

    def _parent_alias(self, port: RunPort) -> bool:
        peers = [peer for peer in self._by_net[port.net] if peer.direction == 'out']
        writers = [peer for peer in peers if self._kinds[peer.record_index] != _PARENT]
        descriptor = self._descriptors[port]
        return (all(peer.bits == port.bits and self._descriptors[peer] == descriptor
                    for peer in peers)
                and (descriptor.tag == 1 or len(writers) == 1)
                and any(port.record_index in self._ancestors[peer.record_index]
                        for peer in writers))

    def _pin_roles(self, index: int, inputs: tuple[RunPort, ...], outputs: tuple[RunPort, ...]
                   ) -> tuple[str | None, tuple[NativePortRole, ...]]:
        kind = self._kinds[index]
        raw = self._records[index]
        pins = inputs + outputs
        unknown = (None, (NativePortRole.UNREVIEWED,) * len(pins))
        if self._phase(index) != 'early':
            return unknown
        if kind == 0 and not pins and si_archive.component(raw)[1] == 0:
            return 'empty', ()
        if kind == _PARENT:
            roles = []
            for port in pins:
                role = NativePortRole.UNREVIEWED
                if self._disconnected(port):
                    role = NativePortRole.DISCONNECTED
                elif self._connected(port):
                    if port.direction == 'in':
                        role = NativePortRole.PARENT_INPUT
                    elif self._parent_alias(port):
                        role = NativePortRole.PARENT_ALIAS
                roles.append(role)
            return 'parent', tuple(roles)
        if kind in (_BIT_PROBE, _WORD_PROBE, _ASSEMBLY_PROBE):
            roles = self._probe_roles(kind, inputs, outputs)
            return ('probe', roles) if roles else unknown
        if not (all(self._connected(port) or self._disconnected(port) for port in inputs)
                and outputs and all(self._connected(port) for port in outputs)):
            return unknown
        input_nets = {port.net for port in inputs}
        output_nets = {port.net for port in outputs}
        if input_nets & output_nets or len(output_nets) != len(outputs):
            return unknown
        ins = tuple(port.bits for port in inputs)
        outs = tuple(port.bits for port in outputs)
        family = self._value_family(raw, kind, ins, outs)
        if family is None:
            return unknown
        if kind in (_BIT_SWITCH, _WORD_SWITCH):
            if self._descriptors[outputs[0]].tag != 1:
                return unknown
            return family, (NativePortRole.READ, NativePortRole.READ,
                            NativePortRole.SWITCH_CONTRIBUTION)
        if any(self._descriptors[port].tag != 0 for port in outputs):
            return unknown
        roles = [NativePortRole.READ if port.bits else NativePortRole.DISCONNECTED
                 for port in inputs]
        if kind == _CONFIGURED_SLICE:
            roles[1] = NativePortRole.CONFIGURATION
            if ins[2]:
                roles[2] = NativePortRole.CONFIGURATION
        for port in outputs:
            if kind == _STATIC_VALUE and port.pin == 1:
                role = NativePortRole.CONFIGURATION
            elif port.bits == 2 and kind in _U1_OUTPUT_KINDS:
                role = NativePortRole.NARROW_WRITE
            else:
                role = NativePortRole.WRITE
            roles.append(role)
        return family, tuple(roles)

    def _probe_roles(self, kind: int, inputs: tuple[RunPort, ...], outputs: tuple[RunPort, ...]
                     ) -> tuple[NativePortRole, ...]:
        if outputs or not inputs or not self._connected(inputs[0]):
            return ()
        if kind == _ASSEMBLY_PROBE:
            if len(inputs) == 2 and inputs[0].bits == 32 and self._disconnected(inputs[1]):
                return NativePortRole.PROBE_INPUT, NativePortRole.DISCONNECTED
            return ()
        widths = (1,) if kind == _BIT_PROBE else (4, 32)
        if len(inputs) == 1 and inputs[0].bits in widths:
            return (NativePortRole.PROBE_INPUT,)
        return ()

    @staticmethod
    def _value_family(raw: bytes, kind: int, ins: tuple[int, ...], outs: tuple[int, ...]
                      ) -> str | None:
        if kind in _PURE_WIDTHS:
            arity, widths = _PURE_WIDTHS[kind]
            if len(outs) == 1 and outs[0] in widths and ins == outs * arity:
                return 'fixed_width'
        elif kind in _COMPARISON_INPUTS:
            if ins in _COMPARISON_INPUTS[kind] and (
                    outs == (1,) or (kind == _EQUAL and outs == (2,))):
                return 'comparison'
        elif kind == _MUX:
            if (outs == (8,) and ins == (1, 8, 8)
                    or outs == (32,) and ins in _WORD_MUX_INPUTS):
                return 'mux'
        elif kind == _ADD:
            if outs == (32, 2) and ins in ((32, 32, 0), (32, 32, 1)):
                return 'add'
        elif kind == 33:
            if outs == (32,) and ins in ((32, 32), (1, 4)):
                return 'fixed_width'
        elif kind in (_DECODER_2, _DECODER_3):
            if (kind == _DECODER_2 and ins == (2,) and outs == (2, 1, 1, 1)
                    or kind == _DECODER_3 and ins == (3, 1)
                    and outs == (1, 1, 2, 2, 1, 1, 1, 1)):
                return 'decoder'
        elif kind in (_BIT_SWITCH, _WORD_SWITCH):
            if (kind == _BIT_SWITCH and ins == (1, 1) and outs == (1,)
                    or kind == _WORD_SWITCH and ins in ((1, 1), (1, 24), (1, 32))
                    and outs == (32,)):
                return 'switch'
        elif kind in (_BUFFER, _SLICE, _CONSTANT, _STATIC_VALUE, _CONFIGURED_SLICE):
            return NativePortBindings._configured_family(raw, kind, ins, outs)
        elif kind in _MAKERS:
            lanes, bits = _MAKERS[kind]
            allowed = (0, 1, 8) if kind == 97 else (bits,)
            if outs == (lanes * bits,) and len(ins) == lanes and all(b in allowed for b in ins):
                return 'maker'
        elif kind in _SPLITTERS:
            lanes, bits = _SPLITTERS[kind]
            widths = (lanes * bits, *_SPLITTER_CONVERSIONS.get(kind, ()))
            if (len(ins) == 1 and ins[0] in widths
                    and (outs == (bits,) * lanes
                         or kind == _SPLITTER_BIT_4 and outs == (1, 1, 1, 2))):
                return 'splitter'
        elif kind in _CONCATENATORS:
            if (len(ins) == _CONCATENATORS[kind] and sum(bool(bits) for bits in ins) >= 2
                    and (kind != 114 or all(ins)) and outs == (sum(ins),)):
                return 'concatenator'
        return None

    @staticmethod
    def _configured_family(raw: bytes, kind: int, ins: tuple[int, ...], outs: tuple[int, ...]
                           ) -> str | None:
        width, = struct.unpack_from('<q', raw, 0xe0)
        length, payload = struct.unpack_from('<QQ', raw, 0xa8)
        has_config = length == 1 and payload != 0
        if kind == _STATIC_VALUE:
            if not ins and len(outs) == 2 and outs[0] == 64 and has_config:
                return 'static_value'
        elif outs == (width,):
            if kind == _CONSTANT and not ins and has_config:
                return 'constant'
            if kind == _SLICE and len(ins) == 1 and ins[0] > 0 and has_config:
                return 'slice'
            if kind == _BUFFER and len(ins) == 1:
                if (ins == outs and width in (1, 3, 8, 32)
                        or ins[0] == 0 and width in (1, 32)
                        or ins[0] in (1, 3) and width == 32):
                    return 'buffer'
            if kind == _CONFIGURED_SLICE:
                extract = width == 1 and ins in ((32, 1, 2), (32, 1, 3), (32, 1, 4))
                truncate = width in (12, 16, 20, 24, 27) and ins == (64, width, 0)
                if extract or truncate:
                    return 'configured_slice'
        return None

    def _classify_action(self, record_index: int) -> NativeActionRoles:
        pins = self._by_record[record_index]
        inputs = tuple(port for (side, _), port in pins.items() if side == 'in')
        outputs = tuple(port for (side, _), port in pins.items() if side == 'out')
        family, roles = self._pin_roles(record_index, inputs, outputs)
        return NativeActionRoles(self.identity, self._order_evidence, record_index,
                                 self._kinds[record_index], self._positions[record_index],
                                 self._phase(record_index), family,
                                 tuple(zip(inputs + outputs, roles, strict=True)))

    def action(self, record_index: int, *, identity: RequestIdentity) -> NativeActionRoles:
        """Report local pin roles, before checking complete net bindings."""
        _require(identity == self.identity, 'port binding request identity mismatch')
        _require(0 <= record_index < len(self._records), 'unknown record index')
        return self._actions[record_index]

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
        role = self._roles[driver_port]
        if role == NativePortRole.CONFIGURATION:
            return unknown(UnknownReason.CONFIGURATION, candidates)
        if role == NativePortRole.NARROW_WRITE:
            return unknown(UnknownReason.PUBLICATION_WIDTH, candidates)
        if role != NativePortRole.WRITE:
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
            if self._roles[port] != NativePortRole.PARENT_ALIAS:
                return unknown(UnknownReason.UNKNOWN_DRIVER, (port,))
            aliases.append(ParentOutputAlias(port, candidates))

        readers = []
        passive = []
        inputs = sorted((port for port in ports if port.direction == 'in'),
                        key=lambda port: (self._positions[port.record_index], port.pin))
        for port in inputs:
            action = self._ordered(port)
            if action.phase != 'early':
                return unknown(UnknownReason.PHASE, (port,))
            role = self._roles[port]
            if role == NativePortRole.PARENT_INPUT:
                passive.append(PassiveInput(port, 'parent'))
            elif role == NativePortRole.PROBE_INPUT:
                passive.append(PassiveInput(port, 'probe'))
            elif role == NativePortRole.CONFIGURATION:
                return unknown(UnknownReason.CONFIGURATION, (port,))
            elif role != NativePortRole.READ:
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
        action = self.action(record_index, identity=identity)
        kind = action.kind
        _require(action.phase == 'early', f'record #{record_index}: unsupported action phase')
        _require(kind in (_BUFFER, _SLICE) and action.family in ('buffer', 'slice'),
                 f'record #{record_index}: unreviewed family shape')
        pins = self._by_record[record_index]
        source, output = pins['in', 0], pins['out', 0]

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
