"""Check SI port bindings against the read-only RV32IM request 2 archive."""

from collections import Counter, defaultdict
from dataclasses import replace
import os
from pathlib import Path
import unittest
from unittest.mock import patch

from services import si_archive
from services.si_port_bindings import (
    BusDriver,
    DisconnectedInput,
    NetBinding,
    PortBindingRejected,
    PortBindings,
    RequestIdentity,
    ValueDriver,
)


TC_ROOT = Path(os.environ.get('TC_TOOLKIT_ROOT', Path(__file__).resolve().parents[1]))
RV32IM = TC_ROOT / 'tmp/si-feedback/rv32im-v6-02/request'
BOARD = 'rv32im'
REQUEST = 2


def family_records(archive: si_archive.RunArchive) -> dict[int, tuple[int, ...]]:
    return {kind: tuple(i for i, raw in enumerate(archive.records) if raw[0] == kind)
            for kind in (80, 101)}


def blocked_slices(archive: si_archive.RunArchive) -> tuple[int, ...]:
    by_net = defaultdict(list)
    for port in archive.ports:
        by_net[port.net].append(port)
    return tuple(sorted({port.record_index for port in archive.ports
                         if archive.records[port.record_index][0] == 101
                         and fails_original_gate(port, by_net[port.net])}))


def fails_original_gate(port: si_archive.RunPort, peers: list[si_archive.RunPort]) -> bool:
    return (sum(peer.direction == 'out' for peer in peers) != 1
            or not any(peer.direction == 'in' for peer in peers)
            or any(peer.bits != port.bits for peer in peers))


def local_value(
    binding: NetBinding,
    enabled: dict[int, int],
    *,
    omit_drivers: tuple[int, ...] = (),
    omit_tail: tuple[int, ...] = (),
) -> tuple[int | None, bool, bool | None]:
    if binding.settlement is None:
        driver, = binding.drivers
        index = driver.port.record_index
        return (None if index in omit_drivers else enabled[index]), False, None
    value, intersection = 0, (1 << binding.bits) - 1
    for driver in binding.drivers:
        index = driver.port.record_index
        if index in enabled and index not in omit_drivers:
            value |= enabled[index]
            intersection &= enabled[index]
    if binding.settlement.owner.record_index in omit_tail:
        return value, False, None
    return value, value > intersection, value >= intersection


class PortBindingsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not RV32IM.is_dir():
            raise unittest.SkipTest(f'missing capture: {RV32IM}')
        cls.archive = si_archive.export_run_archive(RV32IM, board=BOARD, request_index=REQUEST)
        cls.bindings = PortBindings(RV32IM, board=BOARD, request_index=REQUEST)
        cls.identity = RequestIdentity.from_archive(cls.archive)

    def net(self, number):
        return self.bindings.net(number, identity=self.identity)

    def record(self, index):
        return self.bindings.record(index, identity=self.identity)

    def replace_source_evidence(self, source):
        archive = replace(self.archive, source=b'\n'.join(source))
        # Bypass archive authentication only to test its downstream evidence checks.
        with patch.object(si_archive, 'export_run_archive', return_value=archive):
            return PortBindings(RV32IM, board=BOARD, request_index=REQUEST)

    def mutate_statement_evidence(self, *lines):
        source = self.archive.source.split(b'\n')
        for line in lines:
            source[line - 1] = b' ' * len(source[line - 1])
        return self.replace_source_evidence(source)

    def test_request_identity_and_unknown_net_are_rejected(self):
        self.assertEqual(self.bindings.identity, self.identity)
        for field, value in (('request_index', 4), ('pid', 0), ('session_id', 'other'),
                             ('generate_sha256', '0' * 64), ('source_sha256', '0' * 64)):
            with self.subTest(field=field):
                changed = replace(self.identity, **{field: value})
                with self.assertRaisesRegex(PortBindingRejected, 'request identity mismatch'):
                    self.bindings.record(290, identity=changed)
                with self.assertRaisesRegex(PortBindingRejected, 'request identity mismatch'):
                    self.bindings.net(2154, identity=changed)
        with self.assertRaisesRegex(si_archive.Rejected, '未核准'):
            PortBindings(RV32IM, board=BOARD, request_index=4)
        for net in (1, 999999):
            with self.assertRaisesRegex(PortBindingRejected, 'unknown connected net'):
                self.net(net)

    def test_archived_inventory_of_both_families(self):
        records = family_records(self.archive)
        self.assertEqual({kind: len(rows) for kind, rows in records.items()}, {80: 89, 101: 132})
        blocked = blocked_slices(self.archive)
        self.assertEqual(len(blocked), 32)
        focus = set(blocked) | set(records[80])
        focus_nets = {port.net for port in self.archive.ports
                      if port.record_index in focus and port.net > 1}
        self.assertEqual(len(focus_nets), 169)
        all_indices = set(records[80]) | set(records[101])
        family_nets = {port.net for port in self.archive.ports
                       if port.record_index in all_indices and port.net > 1}
        self.assertEqual(len(family_nets), 265)
        for net in family_nets:
            with self.subTest(net=net):
                binding = self.net(net)
                raw_ports = {p for p in self.archive.ports if p.net == net}
                inputs = {p for p in raw_ports if p.direction == 'in'}
                outputs = raw_ports - inputs
                self.assertEqual(binding.identity, self.identity)
                self.assertTrue(binding.boundary.complete)
                self.assertEqual(inputs, {p for r in binding.boundary.readers for p in r.ports}
                                 | {p.port for p in binding.boundary.passive_inputs})
                self.assertEqual(outputs, {p.port for p in binding.drivers}
                                 | {p.port for p in binding.aliases})
                self.assertFalse({p.port for p in binding.drivers}
                                 & {p.port for p in binding.aliases})
        self.assertEqual(len({net for net in focus_nets if self.net(net).aliases}), 17)

        accepted = Counter()
        rejected = {}
        buffer_inputs = Counter()
        for index in sorted(all_indices):
            with self.subTest(index=index):
                try:
                    result = self.record(index)
                except PortBindingRejected as error:
                    rejected[index] = str(error)
                    continue
                self.assertEqual(result.identity, self.identity)
                self.assertIn(index, {d.port.record_index for d in result.output.drivers})
                accepted[result.kind] += 1
                if result.kind == 80:
                    if isinstance(result.input, DisconnectedInput):
                        buffer_inputs['disconnected'] += 1
                    elif result.input.net.bits == result.output.bits:
                        buffer_inputs['same width'] += 1
                    else:
                        buffer_inputs['width conversion'] += 1
        self.assertEqual(accepted, {80: 89, 101: 132})
        self.assertEqual(buffer_inputs, {'disconnected': 10, 'same width': 76, 'width conversion': 3})
        self.assertEqual(rejected, {})

    def test_known_empty_readers_and_unknown_reader_are_distinct(self):
        output = self.record(224).output
        self.assertEqual(output.net, 3281)
        self.assertTrue(output.boundary.complete)
        self.assertEqual(output.boundary.readers, ())
        self.assertEqual(output.boundary.passive_inputs, ())
        self.assertEqual([s.line for s in output.drivers[0].refresh_stores], [1790])
        incomplete = self.mutate_statement_evidence(10290, 6314)
        with self.assertRaisesRegex(PortBindingRejected, 'unknown reader boundary at #212'):
            incomplete.net(2875, identity=self.identity)

    def test_unread_u2_equality_ports_publish_u1(self):
        for record, number, run_line, refresh_line in (
            (61, 3238, 7500, 1618), (237, 3282, 9044, 4167), (410, 3335, 6821, 720),
        ):
            with self.subTest(record=record):
                net = self.net(number)
                driver, = net.drivers
                self.assertEqual((net.bits, driver.port.bits), (2, 2))
                self.assertEqual((driver.port.record_index, driver.run_definition.line),
                                 (record, run_line))
                self.assertEqual(net.boundary.readers, ())
                self.assertEqual(driver.refresh_stores[0].line, refresh_line)
                incomplete = self.mutate_statement_evidence(refresh_line)
                with self.assertRaisesRegex(PortBindingRejected, 'no refresh publication'):
                    incomplete.net(number, identity=self.identity)

    def test_splitter_bit_4_unused_fourth_pin_publishes_u1(self):
        for record, number, run_line, refresh_line in (
            (291, 3332, 8323, 2997), (413, 3336, 6777, 656),
            (507, 3354, 8152, 2699), (550, 3355, 8138, 2676),
        ):
            with self.subTest(record=record):
                net = self.net(number)
                driver, = net.drivers
                self.assertEqual((driver.port.record_index, driver.port.pin, driver.port.bits),
                                 (record, 3, 2))
                self.assertEqual(net.boundary.readers, ())
                self.assertEqual(driver.run_definition.line, run_line)
                self.assertEqual(driver.refresh_stores[0].line, refresh_line)
        source = self.archive.source.split(b'\n')
        source[6777 - 1] = source[6777 - 1].replace(b'>> 3', b'>> 2')
        wrong_lane = self.replace_source_evidence(source)
        with self.assertRaisesRegex(PortBindingRejected, 'unrecognized value write'):
            wrong_lane.net(3336, identity=self.identity)
        source = self.archive.source.split(b'\n')
        source[656 - 1] = source[656 - 1].replace(b'U1 ', b'U2 ')
        wrong_refresh = self.replace_source_evidence(source)
        with self.assertRaisesRegex(PortBindingRejected, 'unknown refresh publication'):
            wrong_refresh.net(3336, identity=self.identity)

    def test_configured_indexer_shape_links_are_not_runtime_inputs(self):
        pins = [port for port in self.archive.ports if port.direction == 'in'
                and self.archive.records[port.record_index][0] == 117]
        configurations = [port for port in pins if port.pin in (1, 2)]
        self.assertEqual(len(configurations), 26)
        for port in configurations:
            with self.subTest(record=port.record_index, pin=port.pin):
                self.bindings.configuration_input(port, identity=self.identity)
        data = next(port for port in pins if port.record_index == 265 and port.pin == 0)
        with self.assertRaisesRegex(PortBindingRejected, 'unrecognized.*configuration input'):
            self.bindings.configuration_input(data, identity=self.identity)
        offset = next(port for port in configurations if port.record_index == 265 and port.pin == 2)
        source = self.archive.source.split(b'\n')
        index = next(i for i, line in enumerate(source) if b'var vid2028 =' in line)
        source[index] = source[index].replace(b'vid2020', b'vid878 ')
        mutated = self.replace_source_evidence(source)
        with self.assertRaisesRegex(PortBindingRejected, 'configuration net 878 has runtime accesses'):
            mutated.configuration_input(offset, identity=self.identity)

    def test_assembly_probe_boundary_requires_empty_run_and_refresh(self):
        net = self.net(990)
        self.assertEqual([(driver.port.record_index, driver.port.pin) for driver in net.drivers],
                         [(80, 0)])
        self.assertEqual(net.boundary.readers, ())
        self.assertEqual([(pin.port.record_index, pin.port.pin, pin.role)
                          for pin in net.boundary.passive_inputs], [(78, 0, 'probe')])
        for mode_offset in (self.archive.run_span[0], self.archive.refresh_span[0]):
            with self.subTest(mode_offset=mode_offset):
                source = self.archive.source.split(b'\n')
                start = self.archive.source[:mode_offset].count(b'\n')
                index = next(i for i in range(start, len(source))
                             if b'// 78 com_probe_wire_asm' in source[i])
                self.assertFalse(source[index + 1].strip())
                witness = b'x'
                source[index + 1] = witness.ljust(len(source[index + 1]))
                mutated = self.replace_source_evidence(source)
                with self.assertRaisesRegex(PortBindingRejected, 'unknown reader boundary at #78'):
                    mutated.net(990, identity=self.identity)

    def test_unread_u2_arithmetic_ports_require_u1_run_and_refresh(self):
        for record, pin, number in ((331, 1, 3333), (416, 0, 3337), (166, 2, 3265)):
            with self.subTest(record=record, pin=pin):
                net = self.net(number)
                driver, = net.drivers
                self.assertEqual((driver.port.record_index, driver.port.pin, net.bits),
                                 (record, pin, 2))
                self.assertEqual(net.boundary.readers, ())
                self.assertEqual(net.boundary.passive_inputs, ())
                refresh, = driver.refresh_stores
                source = self.archive.source.split(b'\n')
                original = source[refresh.line - 1]
                changed = original.replace(b', U1 (', b', U2 (')
                self.assertNotEqual(changed, original)
                source[refresh.line - 1] = changed
                with self.assertRaisesRegex(PortBindingRejected, 'unknown refresh publication'):
                    self.replace_source_evidence(source).net(number, identity=self.identity)
                with self.assertRaisesRegex(PortBindingRejected, 'no refresh publication'):
                    self.mutate_statement_evidence(refresh.line).net(number, identity=self.identity)

                source = self.archive.source.split(b'\n')
                run_line = driver.run_definition.line - 1
                original = source[run_line]
                source[run_line] = original.replace(b' = U1 ', b' = U3 ')
                self.assertNotEqual(source[run_line], original)
                with self.assertRaisesRegex(PortBindingRejected, 'unrecognized value write'):
                    self.replace_source_evidence(source).net(number, identity=self.identity)

        reader, = self.net(1741).boundary.readers
        line = reader.run_value_reads[0].line
        source = self.archive.source.split(b'\n')
        original = source[line - 1]
        changed = original.replace(b'vid1741', b'vid3265')
        self.assertNotEqual(changed, original)
        source[line - 1] = changed
        with self.assertRaisesRegex(PortBindingRejected, 'unbound or unpublished run read'):
            self.replace_source_evidence(source).net(3265, identity=self.identity)

    def test_2875_is_direct_with_parent_alias_and_no_tail(self):
        net = self.net(2875)
        driver, = net.drivers
        alias, = net.aliases
        self.assertIsInstance(driver, ValueDriver)
        self.assertEqual((driver.port.record_index, driver.run_definition.line), (198, 10285))
        self.assertEqual((alias.port.record_index, alias.port.pin), (16, 0))
        self.assertEqual(alias.descendant_drivers, (driver.port,))
        self.assertIsNone(net.settlement)
        self.assertEqual(self.record(212).input.value_version, driver.run_definition)
        self.assertEqual(local_value(net, {198: 1}, omit_tail=(16,)), (1, False, None))
        self.assertEqual(local_value(net, {198: 1}, omit_drivers=(198,)), (None, False, None))
        with self.assertRaisesRegex(PortBindingRejected, 'missing or multiple value definitions'):
            self.mutate_statement_evidence(10285).net(2875, identity=self.identity)
        source = self.archive.source.split(b'\n')
        source[10290 - 1] = source[10290 - 1].replace(b'vid2875', b'zid2875')
        with self.assertRaisesRegex(PortBindingRejected, 'validity read before settlement'):
            self.replace_source_evidence(source).record(212, identity=self.identity)

    def test_2880_value_contributions_and_parent_tail_are_independent(self):
        net = self.net(2880)
        settlement = net.settlement
        self.assertIsNotNone(settlement)
        self.assertEqual((settlement.or_init.line, settlement.and_init.line), (9779, 9780))
        self.assertEqual([(d.port.record_index, d.guard.line, d.or_update.line,
                           d.and_update.line, d.contribution_end.line) for d in net.drivers],
                         [(197, 9781, 9782, 9783, 9784), (168, 10299, 10300, 10301, 10302)])
        self.assertEqual([(p.record_index, p.pin) for p in settlement.tail_visits],
                         [(197, 0), (168, 0), (16, 1)])
        self.assertEqual(net.aliases[0].port, settlement.owner)
        read = self.record(208).input
        self.assertEqual(read.value_version, net.drivers[-1].contribution_end)
        self.assertEqual(read.observed_reader.run_value_reads[0].line, 10307)
        self.assertEqual(read.observed_reader.run_validity_reads, ())
        self.assertEqual((settlement.conflict.line, settlement.halt.line, settlement.validity.line),
                         (10326, 10327, 10329))
        self.assertEqual(local_value(net, {}), (0, False, False))
        self.assertEqual(local_value(net, {168: 1}), (1, False, True))
        self.assertEqual(local_value(net, {168: 1}, omit_drivers=(168,)), (0, False, False))
        self.assertEqual(local_value(net, {197: 1, 168: 1}), (1, False, True))
        self.assertEqual(local_value(net, {197: 0, 168: 1}), (1, True, True))
        self.assertEqual(local_value(net, {197: 0, 168: 1}, omit_tail=(16,)), (1, False, None))
        with self.assertRaisesRegex(PortBindingRejected, 'output #168:0 has no proven'):
            self.mutate_statement_evidence(10300, 10301).net(2880, identity=self.identity)
        with self.assertRaisesRegex(PortBindingRejected, 'missing or multiple bus settlement'):
            self.mutate_statement_evidence(10326, 10327, 10328, 10329).net(
                2880, identity=self.identity,
            )
        for line in (9779, 9780, 9781, 9782, 9783, 9784, 10302, 10327, 10329):
            with self.subTest(line=line), self.assertRaises(PortBindingRejected):
                self.mutate_statement_evidence(line).record(208, identity=self.identity)

    def test_2880_rejects_unfinished_value_and_unavailable_validity(self):
        source = self.archive.source.split(b'\n')
        source[10298 - 1:10310 - 1] = (source[10306 - 1:10310 - 1]
                                      + source[10298 - 1:10306 - 1])
        with self.assertRaisesRegex(PortBindingRejected, 'before all contributions complete'):
            self.replace_source_evidence(source).record(208, identity=self.identity)
        source = self.archive.source.split(b'\n')
        source[10307 - 1] = source[10307 - 1].replace(b'vid2880', b'zid2880')
        with self.assertRaisesRegex(PortBindingRejected, 'validity read before settlement'):
            self.replace_source_evidence(source).record(208, identity=self.identity)

    def test_2880_rejects_early_buffer_with_an_extra_effect(self):
        source = self.archive.source.split(b'\n')
        source[10308 - 1] = b'      halt()'
        with self.assertRaisesRegex(PortBindingRejected, 'unsupported value read before settlement'):
            self.replace_source_evidence(source).record(208, identity=self.identity)

    def test_state_cache_publication_reaches_later_readers(self):
        for net_number, early, cache, reader_index in ((918, 216, 3280, 217),
                                                      (930, 211, 3275, 214)):
            with self.subTest(net=net_number):
                net = self.net(net_number)
                driver, = net.drivers
                reader, = net.boundary.readers
                read, = reader.run_value_reads
                self.assertIsInstance(driver, ValueDriver)
                self.assertEqual((driver.port.record_index, driver.cache.slot), (early, cache))
                self.assertEqual(driver.cache.refresh_load.record_index, early)
                self.assertLess(driver.cache.run_write.line, driver.run_definition.line)
                self.assertEqual(read.record_index, reader_index)
                self.assertLess(driver.run_definition.line, read.line)
                if net_number == 918:
                    commit_line = 7340
                    self.assertLess(driver.run_definition.line, commit_line)
                    self.assertLess(commit_line, read.line)
        derived = self.net(920)
        driver, = derived.drivers
        reader, = derived.boundary.readers
        self.assertEqual(driver.port.record_index, 217)
        self.assertEqual(reader.run_value_reads[0].record_index, 219)

    def test_state_cache_rejects_read_before_publish_and_refresh_from_live_state(self):
        source = self.archive.source.split(b'\n')
        source[7332 - 1:7347 - 1] = (source[7344 - 1:7347 - 1]
                                     + source[7332 - 1:7344 - 1])
        with self.assertRaisesRegex(PortBindingRejected, 'unbound or unpublished run read'):
            self.replace_source_evidence(source).net(918, identity=self.identity)
        source = self.archive.source.split(b'\n')
        source[1414 - 1] = source[1414 - 1].replace(b'3280', b'3279')
        with self.assertRaisesRegex(PortBindingRejected, 'no unique refresh replay'):
            self.replace_source_evidence(source).net(918, identity=self.identity)

    def test_2154_mixed_drivers_cache_and_settled_reader(self):
        net = self.net(2154)
        self.assertEqual([p.port.record_index for p in net.drivers], [54, 56, 55, 28, 3])
        self.assertEqual(net.settlement.owner.record_index, 3)
        caches = [(driver.port.record_index, driver.cache.slot, driver.cache.run_write.line,
                   driver.cache.refresh_load.line)
                  for driver in net.drivers if isinstance(driver, BusDriver) and driver.cache]
        self.assertEqual(caches, [(28, 3178, 9627, 5215), (3, 2922, 9638, 5243)])
        read = self.record(290).input
        self.assertEqual(read.value_version, net.drivers[-1].contribution_end)
        self.assertLess(read.value_version.line, net.settlement.validity.line)
        self.assertEqual(read.observed_reader.run_value_reads[0].line, 9647)
        self.assertEqual(local_value(net, {28: 1}), (1, False, True))
        self.assertEqual(local_value(net, {28: 1}, omit_drivers=(28,)), (0, False, False))
        with self.assertRaisesRegex(PortBindingRejected, 'output #28:0 has no proven'):
            self.mutate_statement_evidence(9624, 9625).net(2154, identity=self.identity)
        with self.assertRaisesRegex(PortBindingRejected, 'missing or ambiguous cache at load #28'):
            self.mutate_statement_evidence(9627).net(2154, identity=self.identity)
        source = self.archive.source.split(b'\n')
        source[9631 - 1:9651 - 1] = (source[9646 - 1:9651 - 1]
                                    + source[9631 - 1:9646 - 1])
        with self.assertRaisesRegex(PortBindingRejected, 'before all contributions complete'):
            self.replace_source_evidence(source).record(290, identity=self.identity)


if __name__ == '__main__':
    unittest.main()
