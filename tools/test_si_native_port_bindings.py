"""Exercise native SI port bindings and compare the legacy RV32IM oracle."""

from collections import Counter
from dataclasses import replace
import struct
import unittest
from unittest.mock import patch

from services import si_archive
from services.circuit_graph import COMPONENT
from services.si_archive import RunPort
from services.si_native_port_bindings import (
    NativeBindingUnknown,
    NativeNetBinding,
    NativePortBindings,
    UnknownReason,
)
from services.si_port_bindings import (
    DisconnectedInput,
    PortBindingRejected,
    PortBindings,
    RequestIdentity,
    ValueDriver,
)
from tools.test_si_port_bindings import BOARD, REQUEST, RV32IM, family_records


def observed_order_fixture(archive):
    orders = []
    for span in (archive.run_span, archive.refresh_span):
        indices = []
        for line in archive.source[slice(*span)].decode('utf-8').splitlines():
            match = COMPONENT.fullmatch(line)
            if match:
                indices.append(int(match[1]))
        orders.append(tuple(indices))
    if orders[0] != orders[1]:
        raise AssertionError('legacy annotation order differs between modes')
    return orders[0]


def _event(identity, phase, seq, body, tid=77):
    session = int(si_archive.sha(identity.session_id.encode())[:16], 16)
    session_key = int.from_bytes(session.to_bytes(8, 'big'), 'little')
    return si_archive.HEADER.pack(b'TCSTRM04', session_key, identity.pid,
                                  identity.request_index, tid, seq,
                                  si_archive.PHASES.index(phase)) + body


def native_snapshots(*, order=(2, 0, 1), late=(), wrong_driver=False,
                     extra_driver=False, reader_kind=101, refresh_word=0):
    # Writer #2 drives #0. #0 drives the parent alias at #1 and has no readers.
    identity = RequestIdentity('fixture', 2, 'native-fixture', 42, si_archive.EXE_SHA,
                               si_archive.COMPILER_SHA, '', '')
    records = []
    port_blocks = []
    middle = (80, (1, 10)) if extra_driver else (78, (None, 10 if wrong_driver else 11))
    rows = ((reader_kind, (10, 11)), middle, (80, (1, 10)))
    for index, (kind, pins) in enumerate(rows):
        raw = bytearray(si_archive.STRIDE)
        raw[0] = kind
        raw[0x20] = index in late
        struct.pack_into('<qq', raw, 8, index + 100,
                         101 if index == 0 and not extra_driver else 0)
        struct.pack_into('<Q', raw, 0xe0, 1)
        if kind == 101:
            struct.pack_into('<QQ', raw, 0xa8, 1, 1)
        for side, net in enumerate(pins):
            length = int(net is not None)
            struct.pack_into('<Q', raw, 0x30 + side * 16, length)
            port_blocks.append(struct.pack('<IBBH4x', index, side, 0, length))
            if net is not None:
                port = bytearray(0x50)
                extent, variant = (256, 1) if net == 1 else (1, 0)
                struct.pack_into('<QQB', port, 8, net, extent, variant)
                struct.pack_into('<Q', port, 0x38, int(net != 1))
                if index == 2 and side == 1:
                    struct.pack_into('<h', port, 0x40, refresh_word)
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


def build_native(**kwargs):
    identity, preorder, generate = native_snapshots(**kwargs)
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


class ObservedOrderFixture(NativePortBindings):
    def __init__(self, archive, generate_event):
        identity = RequestIdentity.from_archive(archive)
        self._load_generate(identity, generate_event, generate_event[si_archive.HEADER.size:])
        self._set_order(observed_order_fixture(archive), 'observed_region')


class NativePortBindingsArchiveTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not RV32IM.is_dir():
            raise unittest.SkipTest(f'missing capture: {RV32IM}')
        cls.archive = si_archive.export_run_archive(RV32IM, board=BOARD, request_index=REQUEST)
        cls.identity = RequestIdentity.from_archive(cls.archive)
        seq = dict(cls.archive.events)['generate_enter']
        cls.generate_event = si_archive.read_file(RV32IM / f'e-{seq}.bin', si_archive.FILE_LIMIT)
        cls.bindings = ObservedOrderFixture(cls.archive, cls.generate_event)
        cls.oracle = PortBindings(RV32IM, board=BOARD, request_index=REQUEST)

    def test_production_requires_indices_on_the_original_capture(self):
        seq = dict(self.archive.events)['preorder_return']
        preorder = si_archive.read_file(RV32IM / f'e-{seq}.bin', si_archive.FILE_LIMIT)
        with self.assertRaisesRegex(si_archive.Rejected, '缺下标正文'):
            NativePortBindings(identity=self.identity, preorder_return=preorder,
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
        self.assertEqual(accepted, {80: 6, 101: 62})
        self.assertEqual(Counter(net_results.values()), {
            'direct': 93,
            UnknownReason.UNKNOWN_READER: 132,
            UnknownReason.UNKNOWN_DRIVER: 28,
            UnknownReason.TAGGED_NET: 11,
            UnknownReason.PHASE: 1,
        })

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


if __name__ == '__main__':
    unittest.main()
