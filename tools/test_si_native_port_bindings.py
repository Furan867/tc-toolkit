"""Exercise native SI port bindings and compare the legacy RV32IM oracle."""

from collections import Counter, defaultdict
from dataclasses import dataclass, replace
import re
import struct
import unittest
from unittest.mock import patch

from services import si_archive
from services.si_archive import RunPort
from services.si_native_port_bindings import (
    NativeBindingUnknown,
    NativeNetBinding,
    NativePortBindings,
    NativePortRole,
    UnknownReason,
)
from services.si_port_bindings import (
    DisconnectedInput,
    PortBindingRejected,
    PortBindings,
    RequestIdentity,
    ValueDriver,
    classify_shared_actions,
    _phase,
)
from tools.check_si_native_port_bindings import load_observed_bindings
from tools.test_si_archive import COUNTER as COUNTER_ARCHIVE
from tools.test_si_port_bindings import BOARD, REQUEST, RV32IM, family_records


def _event(identity, phase, seq, body, tid=77):
    session = int(si_archive.sha(identity.session_id.encode())[:16], 16)
    session_key = int.from_bytes(session.to_bytes(8, 'big'), 'little')
    return si_archive.HEADER.pack(b'TCSTRM04', session_key, identity.pid,
                                  identity.request_index, tid, seq,
                                  si_archive.PHASES.index(phase)) + body


@dataclass(frozen=True)
class CapturePin:
    net: int
    bits: int = 1
    tag: int = 0
    variant: int = 0
    extent: int = 1
    refresh_word: int = 0


DISCONNECTED = CapturePin(1, 0, variant=1, extent=256)


@dataclass(frozen=True)
class CaptureRecord:
    kind: int
    inputs: tuple[CapturePin, ...] = ()
    outputs: tuple[CapturePin, ...] = ()
    parent: int = 0
    width: int = 1
    config_length: int = 0


def capture_events(rows, order, *, late=()):
    identity = RequestIdentity('fixture', 2, 'native-fixture', 42, si_archive.EXE_SHA,
                               si_archive.COMPILER_SHA, '', '')
    records = []
    port_blocks = []
    for index, row in enumerate(rows):
        raw = bytearray(si_archive.STRIDE)
        raw[0] = row.kind
        raw[0x20] = index in late
        struct.pack_into('<qq', raw, 8, index + 100, row.parent)
        struct.pack_into('<Q', raw, 0xe0, row.width)
        struct.pack_into('<QQ', raw, 0xa8, row.config_length, bool(row.config_length))
        for side, pins in enumerate((row.inputs, row.outputs)):
            struct.pack_into('<Q', raw, 0x30 + side * 16, len(pins))
            port_blocks.append(struct.pack('<IBBH4x', index, side, 0, len(pins)))
            for pin in pins:
                port = bytearray(0x50)
                port[0] = pin.tag
                struct.pack_into('<QQB', port, 8, pin.net, pin.extent, pin.variant)
                struct.pack_into('<Qh', port, 0x38, pin.bits, pin.refresh_word)
                port_blocks.append(port)
        records.append(raw)
    table = b''.join(records)
    generate = bytearray(96)
    struct.pack_into('<QQ', generate, 80, len(records), 1)
    gen = _event(identity, 'generate_enter', 15, generate + table + b''.join(port_blocks))
    identity = replace(identity, generate_sha256=si_archive.sha(gen))
    preorder = bytearray(si_archive.PREORDER_RECORDS_AT)
    struct.pack_into('<QQ', preorder, si_archive.PREORDER_OUT_AT, len(records), 1)
    struct.pack_into('<QQ', preorder, si_archive.PREORDER_OUT_AT + 0x80, len(records), 1)
    trailer = si_archive.PREORDER_ORDER_TAG + struct.pack(f'<{len(order)}q', *order)
    native = _event(identity, 'preorder_return', 14, preorder + table + trailer)
    return identity, native, gen


def native_snapshots(*, order=(2, 0, 1), late=(), wrong_driver=False,
                     extra_driver=False, reader_kind=101, refresh_word=0):
    # Writer #2 drives #0. #0 drives the parent alias at #1 and has no readers.
    middle = (CaptureRecord(80, (DISCONNECTED,), (CapturePin(10),)) if extra_driver else
              CaptureRecord(78, outputs=(CapturePin(10 if wrong_driver else 11),)))
    rows = (
        CaptureRecord(reader_kind, (CapturePin(10),), (CapturePin(11),),
                      parent=0 if extra_driver else 101, config_length=int(reader_kind == 101)),
        middle,
        CaptureRecord(80, (DISCONNECTED,), (CapturePin(10, refresh_word=refresh_word),)),
    )
    return capture_events(rows, order, late=late)


def build_native(snapshot=None, **kwargs):
    identity, preorder, generate = snapshot if snapshot is not None else native_snapshots(**kwargs)
    return NativePortBindings(identity=identity, preorder_return=preorder, generate_enter=generate)


class NativePortBindingsTest(unittest.TestCase):
    def test_native_order_and_explicit_empty_readers(self):
        # Production has no archive path or SI bytes and reads no files.
        with patch.object(si_archive, 'read_file', side_effect=AssertionError('file read')):
            bindings = build_native()
            result = bindings.record(0, identity=bindings.identity)
        self.assertEqual(result.output.order_evidence, 'captured_index_array')
        self.assertEqual(result.output.readers, ())
        self.assertEqual(result.output.passive_inputs, ())
        self.assertEqual(result.output.aliases[0].port, RunPort(1, 'out', 0, 11, 1))
        self.assertEqual(result.input.net.driver.port, RunPort(2, 'out', 0, 10, 1))
        self.assertEqual(result.input.net.driver.position, 0)
        self.assertEqual(result.input.net.readers[0].position, 1)
        with self.assertRaisesRegex(PortBindingRejected, 'request identity mismatch'):
            bindings.net(10, identity=replace(bindings.identity, request_index=3))

    def test_wrong_record_phase_or_read_before_driver(self):
        for options, reason in (({'late': (2,)}, UnknownReason.PHASE),
                                ({'late': (0,)}, UnknownReason.PHASE),
                                ({'order': (0, 2, 1)}, UnknownReason.ORDER)):
            with self.subTest(options=options):
                bindings = build_native(**options)
                result = bindings.net(10, identity=bindings.identity)
                self.assertIsInstance(result, NativeBindingUnknown)
                self.assertEqual(result.reason, reason)
                with self.assertRaises(PortBindingRejected):
                    bindings.record(0, identity=bindings.identity)

    def test_wrong_driver_is_not_discarded_as_an_alias(self):
        bindings = build_native(wrong_driver=True)
        unknown = bindings.net(10, identity=bindings.identity)
        self.assertIsInstance(unknown, NativeBindingUnknown)
        self.assertEqual(unknown.reason, UnknownReason.UNKNOWN_DRIVER)
        self.assertEqual(unknown.ports, (RunPort(1, 'out', 0, 10, 1),))
        with self.assertRaisesRegex(PortBindingRejected, 'unreviewed driver'):
            bindings.record(2, identity=bindings.identity)
        bindings = build_native(extra_driver=True)
        competing = bindings.net(10, identity=bindings.identity)
        self.assertEqual(competing.reason, UnknownReason.MULTIPLE_OUTPUTS)
        self.assertEqual({port.record_index for port in competing.ports}, {1, 2})

    def test_unreviewed_direct_refresh_metadata(self):
        bindings = build_native(refresh_word=2)
        unknown = bindings.net(10, identity=bindings.identity)
        self.assertIsInstance(unknown, NativeBindingUnknown)
        self.assertEqual(unknown.reason, UnknownReason.REFRESH_METADATA)
        self.assertEqual(unknown.ports, (RunPort(2, 'out', 0, 10, 1),))

    def test_unknown_reader_is_not_an_empty_boundary(self):
        bindings = build_native(reader_kind=95)
        unknown = bindings.net(10, identity=bindings.identity)
        self.assertIsInstance(unknown, NativeBindingUnknown)
        self.assertEqual(unknown.reason, UnknownReason.UNKNOWN_READER)
        self.assertEqual(unknown.ports, (RunPort(0, 'in', 0, 10, 1),))

    def test_switch_reads_both_connected_pins_but_tagged_output_stays_unbound(self):
        direct = CapturePin(10)
        tagged = CapturePin(20, tag=1, variant=1)
        writer = CaptureRecord(2, outputs=(direct,))
        switch = CaptureRecord(12, (direct, direct), (tagged,))
        bindings = build_native(capture_events((switch, writer), (1, 0)))
        net = bindings.net(10, identity=bindings.identity)
        self.assertIsInstance(net, NativeNetBinding)
        self.assertEqual(net.driver.port, RunPort(1, 'out', 0, 10, 1))
        self.assertEqual(tuple(reader.port.pin for reader in net.readers), (0, 1))
        self.assertEqual(bindings.net(20, identity=bindings.identity).reason,
                         UnknownReason.TAGGED_NET)
        action = bindings.action(0, identity=bindings.identity)
        self.assertEqual(action.order_evidence, 'captured_index_array')
        self.assertEqual(dict(action.pins)[RunPort(0, 'out', 0, 20, 1)],
                         NativePortRole.SWITCH_CONTRIBUTION)

        for malformed in (replace(switch, outputs=(CapturePin(20),)),
                          replace(switch, inputs=(direct, DISCONNECTED))):
            with self.subTest(malformed=malformed):
                bindings = build_native(capture_events((malformed, writer), (1, 0)))
                result = bindings.net(10, identity=bindings.identity)
                self.assertEqual(result.reason, UnknownReason.UNKNOWN_READER)
                self.assertEqual(result.ports, (RunPort(0, 'in', 0, 10, 1),))

    def test_configuration_and_value_pins_are_distinct(self):
        value = CapturePin(10, 32)
        width = CapturePin(20)
        offset = CapturePin(30, 2)
        rows = (
            CaptureRecord(117, (value, width, offset), (CapturePin(40),)),
            CaptureRecord(80, (DISCONNECTED,), (value,), width=32),
            CaptureRecord(2, outputs=(width,)),
            CaptureRecord(90, outputs=(CapturePin(50, 64), offset), config_length=1),
        )
        bindings = build_native(capture_events(rows, (1, 2, 3, 0)))
        self.assertIsInstance(bindings.net(10, identity=bindings.identity), NativeNetBinding)
        self.assertIsInstance(bindings.net(40, identity=bindings.identity), NativeNetBinding)
        self.assertIsInstance(bindings.net(50, identity=bindings.identity), NativeNetBinding)
        for net, pin in ((20, RunPort(0, 'in', 1, 20, 1)), (30, RunPort(3, 'out', 1, 30, 2))):
            result = bindings.net(net, identity=bindings.identity)
            self.assertEqual(result.reason, UnknownReason.CONFIGURATION)
            self.assertEqual(result.ports, (pin,))
        missing_config = replace(rows[3], config_length=0)
        bindings = build_native(capture_events((*rows[:3], missing_config), (1, 2, 3, 0)))
        self.assertEqual(bindings.net(50, identity=bindings.identity).reason,
                         UnknownReason.UNKNOWN_DRIVER)

    def test_splitter_writes_each_reviewed_pin_and_rejects_duplicate_output(self):
        source = CapturePin(10, 3)
        writer = CaptureRecord(46, outputs=(source,), width=3, config_length=1)
        splitter = CaptureRecord(109, (source,), (CapturePin(20), CapturePin(30)))
        bindings = build_native(capture_events((splitter, writer), (1, 0)))
        self.assertIsInstance(bindings.net(10, identity=bindings.identity), NativeNetBinding)
        for pin, net in enumerate((20, 30)):
            result = bindings.net(net, identity=bindings.identity)
            self.assertEqual(result.driver.port, RunPort(0, 'out', pin, net, 1))
        malformed = replace(splitter, outputs=(CapturePin(20), CapturePin(20)))
        bindings = build_native(capture_events((malformed, writer), (1, 0)))
        self.assertEqual(bindings.net(10, identity=bindings.identity).reason,
                         UnknownReason.UNKNOWN_READER)
        self.assertEqual(bindings.net(20, identity=bindings.identity).reason,
                         UnknownReason.MULTIPLE_OUTPUTS)

    def test_narrow_publication_does_not_change_the_physical_net_width(self):
        value = CapturePin(10, 4)
        output = CapturePin(20, 2)
        compare = CaptureRecord(26, (value, value), (output,), width=4)
        writer = CaptureRecord(46, outputs=(value,), width=4, config_length=1)
        bindings = build_native(capture_events((compare, writer), (1, 0)))
        self.assertIsInstance(bindings.net(10, identity=bindings.identity), NativeNetBinding)
        result = bindings.net(20, identity=bindings.identity)
        self.assertEqual(result.reason, UnknownReason.PUBLICATION_WIDTH)
        self.assertEqual(result.ports, (RunPort(0, 'out', 0, 20, 2),))

    def test_probe_and_disconnected_pin_need_reviewed_shapes(self):
        value = CapturePin(10, 32)
        writer = CaptureRecord(80, (DISCONNECTED,), (value,), width=32)
        probe = CaptureRecord(51, (value, DISCONNECTED))
        bindings = build_native(capture_events((probe, writer), (0, 1)))
        net = bindings.net(10, identity=bindings.identity)
        self.assertIsInstance(net, NativeNetBinding)
        self.assertEqual(net.readers, ())
        self.assertEqual(net.passive_inputs[0].port, RunPort(0, 'in', 0, 10, 32))
        for malformed in (replace(probe, outputs=(CapturePin(20),)),
                          replace(probe, inputs=(value, replace(DISCONNECTED, variant=0)))):
            with self.subTest(malformed=malformed):
                bindings = build_native(capture_events((malformed, writer), (1, 0)))
                self.assertEqual(bindings.net(10, identity=bindings.identity).reason,
                                 UnknownReason.UNKNOWN_READER)

    def test_explicit_observed_order_cannot_replace_a_capture(self):
        identity, preorder, generate = native_snapshots()
        with self.assertRaisesRegex(PortBindingRejected, 'legacy preorder snapshot'):
            NativePortBindings.from_observed_order(
                identity=identity, preorder_return=preorder, generate_enter=generate,
                observed_order=(2, 0, 1),
            )
        legacy = preorder[:-len(si_archive.PREORDER_ORDER_TAG) - 3 * 8]
        for invalid in ((2, 0, 0), (2, 0, 1.0), (2, 0, True), (2, 0, 3)):
            with self.subTest(invalid=invalid):
                with self.assertRaisesRegex(PortBindingRejected, 'complete record permutation'):
                    NativePortBindings.from_observed_order(
                        identity=identity, preorder_return=legacy, generate_enter=generate,
                        observed_order=invalid,
                    )

    def test_missing_captured_port_block_cannot_become_an_empty_boundary(self):
        identity, preorder, generate = native_snapshots()
        incomplete = generate[:-12 - 0x50]
        identity = replace(identity, generate_sha256=si_archive.sha(incomplete))
        with self.assertRaisesRegex(si_archive.Rejected, '缺端口块'):
            build_native((identity, preorder, incomplete))

    def test_wrong_event_phase_and_request_are_rejected(self):
        identity, order, generate = native_snapshots()
        body = order[si_archive.HEADER.size:]
        for event, expected in (
            (_event(identity, 'preorder_enter', 14, body), 'phase mismatch'),
            (_event(replace(identity, request_index=3), 'preorder_return', 14, body),
             'identity or phase mismatch'),
            (_event(identity, 'preorder_return', 14, body, tid=78), 'request window'),
            (_event(identity, 'preorder_return', 16, body), 'request window'),
        ):
            with self.subTest(expected=expected):
                with self.assertRaisesRegex(PortBindingRejected, expected):
                    NativePortBindings(identity=identity, preorder_return=event,
                                       generate_enter=generate)

    def test_missing_duplicate_and_foreign_native_order_are_rejected(self):
        identity, order, generate = native_snapshots(order=(0, 0, 1))
        with self.assertRaisesRegex(si_archive.Rejected, '重复'):
            NativePortBindings(identity=identity, preorder_return=order, generate_enter=generate)
        identity, order, generate = native_snapshots()
        without_indices = order[:-len(si_archive.PREORDER_ORDER_TAG) - 3 * 8]
        with self.assertRaisesRegex(si_archive.Rejected, '缺下标正文'):
            NativePortBindings(identity=identity, preorder_return=without_indices,
                               generate_enter=generate)
        foreign_record = bytearray(order)
        foreign_record[si_archive.HEADER.size + si_archive.PREORDER_RECORDS_AT] = 80
        with self.assertRaisesRegex(PortBindingRejected, 'record identities differ'):
            NativePortBindings(identity=identity, preorder_return=bytes(foreign_record),
                               generate_enter=generate)


class NativePortBindingsArchiveTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not RV32IM.is_dir():
            raise unittest.SkipTest(f'missing capture: {RV32IM}')
        cls.archive = si_archive.export_run_archive(RV32IM, board=BOARD, request_index=REQUEST)
        cls.identity = RequestIdentity.from_archive(cls.archive)
        events = dict(cls.archive.events)
        cls.preorder_event = si_archive.read_file(
            RV32IM / f'e-{events["preorder_return"]}.bin', si_archive.FILE_LIMIT,
        )
        cls.generate_event = si_archive.read_file(
            RV32IM / f'e-{events["generate_enter"]}.bin', si_archive.FILE_LIMIT,
        )
        cls.bindings = load_observed_bindings(RV32IM, cls.archive)
        cls.oracle = PortBindings(RV32IM, board=BOARD, request_index=REQUEST)

    def test_production_requires_indices_on_the_original_capture(self):
        with self.assertRaisesRegex(si_archive.Rejected, '缺下标正文'):
            NativePortBindings(identity=self.identity, preorder_return=self.preorder_event,
                               generate_enter=self.generate_event)

    def check_net(self, native, observed):
        self.assertEqual(native.identity, self.identity)
        self.assertEqual(native.order_evidence, 'observed_region')
        self.assertEqual((native.net, native.bits), (observed.net, observed.bits))
        self.assertIsNone(observed.settlement)
        driver, = observed.drivers
        self.assertIsInstance(driver, ValueDriver)
        self.assertEqual(native.driver.port, driver.port)
        self.assertEqual({reader.port for reader in native.readers},
                         {pin for reader in observed.boundary.readers for pin in reader.ports})
        for reader in observed.boundary.readers:
            self.assertTrue(reader.run_value_reads)
            self.assertTrue(reader.refresh_loads)
            self.assertEqual(reader.run_validity_reads, ())
        self.assertEqual(native.aliases, observed.aliases)
        self.assertEqual(set(native.passive_inputs), set(observed.boundary.passive_inputs))

    def test_every_family_record_and_its_connected_nets(self):
        accepted = Counter()
        net_results = {}
        records = family_records(self.archive)
        self.assertEqual({kind: len(indices) for kind, indices in records.items()},
                         {80: 89, 101: 132})
        by_index = {}
        for port in self.archive.ports:
            by_index.setdefault(port.record_index, []).append(port)
        for kind, indices in records.items():
            for index in indices:
                with self.subTest(kind=kind, record=index):
                    usable = True
                    for port in by_index[index]:
                        if port.net == 1:
                            continue
                        native = self.bindings.net(port.net, identity=self.identity)
                        observed = self.oracle.net(port.net, identity=self.identity)
                        if isinstance(native, NativeBindingUnknown):
                            self.assertIsInstance(native.reason, UnknownReason)
                            self.assertTrue(native.ports)
                            net_results[port.net] = native.reason
                            usable = False
                        else:
                            self.check_net(native, observed)
                            net_results[port.net] = 'direct'
                    if not usable:
                        with self.assertRaises(PortBindingRejected):
                            self.bindings.record(index, identity=self.identity)
                        continue
                    native_record = self.bindings.record(index, identity=self.identity)
                    observed_record = self.oracle.record(index, identity=self.identity)
                    self.assertEqual(native_record.input.port, observed_record.input.port)
                    self.assertEqual(isinstance(native_record.input, DisconnectedInput),
                                     isinstance(observed_record.input, DisconnectedInput))
                    self.assertEqual(native_record.output.driver.port.record_index, index)
                    accepted[kind] += 1
        self.assertEqual(accepted, {80: 62, 101: 117})
        self.assertEqual(Counter(net_results.values()), {
            'direct': 244,
            UnknownReason.UNKNOWN_READER: 7,
            UnknownReason.UNKNOWN_DRIVER: 1,
            UnknownReason.TAGGED_NET: 11,
            UnknownReason.PHASE: 2,
        })

    def test_every_direct_net_in_the_request_matches_the_observed_boundary(self):
        counts = Counter()
        for net in sorted({port.net for port in self.archive.ports if port.net > 1}):
            with self.subTest(net=net):
                native = self.bindings.net(net, identity=self.identity)
                if isinstance(native, NativeBindingUnknown):
                    counts[native.reason] += 1
                elif net == 990:
                    # The legacy boundary whitelist lacks the assembly probe.
                    self.assertEqual(native.driver.port, RunPort(80, 'out', 0, 990, 32))
                    self.assertEqual(native.readers, ())
                    self.assertEqual([row.port for row in native.passive_inputs],
                                     [RunPort(78, 'in', 0, 990, 32)])
                    counts['direct'] += 1
                else:
                    self.check_net(native, self.oracle.net(net, identity=self.identity))
                    counts['direct'] += 1
        self.assertEqual(counts, {
            'direct': 513,
            UnknownReason.CONFIGURATION: 13,
            UnknownReason.PUBLICATION_WIDTH: 17,
            UnknownReason.TAGGED_NET: 39,
            UnknownReason.UNKNOWN_DRIVER: 14,
            UnknownReason.UNKNOWN_READER: 17,
            UnknownReason.PHASE: 5,
        })

    def test_all_rv32im_actions_against_both_emitter_regions(self):
        counts = verify_archived_action_roles(self, self.archive, self.bindings)
        self.assertEqual(sum(counts.values()), 692)
        self.assertEqual(counts[None], 36)

    def test_original_zero_reader_and_parent_alias(self):
        unused = self.bindings.net(3281, identity=self.identity)
        self.assertIsInstance(unused, NativeNetBinding)
        self.assertEqual(unused.driver.port.record_index, 224)
        self.assertEqual(unused.readers, ())
        self.check_net(unused, self.oracle.net(3281, identity=self.identity))
        aliased = self.bindings.net(2875, identity=self.identity)
        self.assertIsInstance(aliased, NativeNetBinding)
        self.assertEqual(aliased.driver.port.record_index, 198)
        self.assertEqual(aliased.aliases[0].port.record_index, 16)
        self.check_net(aliased, self.oracle.net(2875, identity=self.identity))

    def test_direct_binding_leaves_state_versions_to_the_archived_state_binding(self):
        for net, early, late, reader in ((918, 216, 691, 217), (930, 211, 690, 214)):
            with self.subTest(net=net):
                result = self.bindings.net(net, identity=self.identity)
                self.assertIsInstance(result, NativeBindingUnknown)
                self.assertEqual(result.reason, UnknownReason.UNKNOWN_DRIVER)
                self.assertEqual(result.ports[0].record_index, early)
                commit = self.bindings.action(late, identity=self.identity)
                self.assertEqual(commit.phase, 'late')
                self.assertIsNone(commit.family)
                observed = self.oracle.net(net, identity=self.identity)
                driver, = observed.drivers
                self.assertIsInstance(driver, ValueDriver)
                self.assertEqual(driver.port, result.ports[0])
                self.assertIsNotNone(driver.cache)
                self.assertEqual({read.record_index for row in observed.boundary.readers
                                  for read in row.run_value_reads}, {reader})

    def test_parent_tail_pins_remain_aliases_and_require_settlement(self):
        run = _phase(self.archive, 'run')
        actions = classify_shared_actions(RV32IM, self.archive, tuple(run.comments), late=run.late)
        tails = {bus.owner for action in actions if action.role == 'parent_tail'
                 for bus in action.buses if bus.owner.record_index == action.record_index}
        self.assertEqual(tails, {RunPort(14, 'out', 0, 1648, 1),
                                RunPort(16, 'out', 1, 2880, 32),
                                RunPort(16, 'out', 2, 2730, 32),
                                RunPort(16, 'out', 3, 1726, 1)})
        for port in tails:
            with self.subTest(net=port.net):
                action = self.bindings.action(port.record_index, identity=self.identity)
                self.assertEqual(dict(action.pins)[port], NativePortRole.PARENT_ALIAS)
                result = self.bindings.net(port.net, identity=self.identity)
                self.assertIsInstance(result, NativeBindingUnknown)
                self.assertEqual(result.reason, UnknownReason.TAGGED_NET)

    def test_real_multidriver_nets_require_settlement(self):
        for net, drivers in ((2880, {197, 168}), (2154, {54, 56, 55, 28, 3})):
            with self.subTest(net=net):
                actual = self.bindings.net(net, identity=self.identity)
                self.assertIsInstance(actual, NativeBindingUnknown)
                self.assertEqual(actual.reason, UnknownReason.TAGGED_NET)
                original = self.oracle.net(net, identity=self.identity)
                self.assertEqual({driver.port.record_index for driver in original.drivers},
                                 drivers)
                self.assertTrue(drivers <= {port.record_index for port in actual.ports
                                            if port.direction == 'out'})


def verify_archived_action_roles(test, archive, bindings):
    run, refresh = _phase(archive, 'run'), _phase(archive, 'refresh')
    run_lines, refresh_lines, ports = (defaultdict(list) for _ in range(3))
    for phase, lines in ((run, run_lines), (refresh, refresh_lines)):
        for statement in phase.statements:
            lines[statement.action.record_index].append(statement.text)
    for port in archive.ports:
        ports[port.record_index].append(port)
    counts = Counter()
    for position, index in enumerate(run.comments):
        with test.subTest(record=index):
            action = bindings.action(index, identity=bindings.identity)
            counts[action.family] += 1
            test.assertEqual((action.record_index, action.kind, action.position),
                             (index, archive.records[index][0], position))
            test.assertEqual(action.order_evidence, 'observed_region')
            test.assertEqual(action.phase, 'late' if index in run.late else 'early')
            test.assertEqual(index in run.late, index in refresh.late)
            test.assertCountEqual((port for port, _ in action.pins), ports[index])
            if action.family in ('empty', 'probe'):
                test.assertEqual((run_lines[index], refresh_lines[index]), ([], []))
            run_body = '\n'.join(run_lines[index])
            refresh_body = '\n'.join(refresh_lines[index])
            for port, role in action.pins:
                net = port.net
                load = re.search(rf'load\(<U\d+>, #SIMULATION_STATE \+ {net}\)', refresh_body)
                store = rf'^store\(#SIMULATION_STATE \+ {net}, U'
                value = rf'\bvid{net}\b'
                if role == NativePortRole.READ:
                    test.assertRegex(run_body, value)
                    test.assertIsNotNone(load)
                elif role in (NativePortRole.WRITE, NativePortRole.NARROW_WRITE):
                    width = port.bits if role == NativePortRole.WRITE else 1
                    test.assertRegex(run_body, rf'(?m)^var vid{net} = U{width} ')
                    test.assertRegex(refresh_body, rf'(?m){store}{width}\b')
                elif role == NativePortRole.SWITCH_CONTRIBUTION:
                    test.assertRegex(run_body, rf'(?m)^vid{net} \|= ')
                    test.assertRegex(refresh_body,
                                     rf'(?m)^store\(#SIMULATION_STATE \+ {net}, value\)')
                elif role in (NativePortRole.PARENT_INPUT, NativePortRole.PROBE_INPUT,
                              NativePortRole.CONFIGURATION):
                    if port.direction == 'in':
                        test.assertNotRegex(run_body, value)
                        test.assertIsNone(load)
                    else:
                        test.assertNotRegex(run_body, rf'(?m)^var vid{net} = ')
                        test.assertNotRegex(refresh_body, rf'(?m){store}')
                elif role == NativePortRole.PARENT_ALIAS:
                    test.assertNotRegex(run_body, rf'(?m)^(var vid{net} = |vid{net} \|= )')
                elif role == NativePortRole.DISCONNECTED:
                    test.assertEqual((port.net, port.bits), (1, 0))
    return counts


class NativePortBindingsCounterArchiveTest(unittest.TestCase):
    def test_counter_legacy_window_has_explicit_observed_order(self):
        if not COUNTER_ARCHIVE.is_dir():
            self.skipTest(f'missing capture: {COUNTER_ARCHIVE}')
        archive = si_archive.export_run_archive(COUNTER_ARCHIVE, board='counter', request_index=4)
        bindings = load_observed_bindings(COUNTER_ARCHIVE, archive)
        counts = verify_archived_action_roles(self, archive, bindings)
        self.assertEqual(sum(counts.values()), 53)
        events = dict(archive.events)
        preorder = COUNTER_ARCHIVE / f'e-{events["preorder_return"]}.bin'
        generate = COUNTER_ARCHIVE / f'e-{events["generate_enter"]}.bin'
        with self.assertRaisesRegex(si_archive.Rejected, '缺下标正文'):
            NativePortBindings(
                identity=bindings.identity,
                preorder_return=si_archive.read_file(preorder, si_archive.FILE_LIMIT),
                generate_enter=si_archive.read_file(generate, si_archive.FILE_LIMIT),
            )


if __name__ == '__main__':
    unittest.main()
