from dataclasses import replace
from pathlib import Path
from types import SimpleNamespace
import unittest

from check_run_families import (
    FamilyRecord, FamilySpec, Rejected, RunPort, SavedConstant, Selection,
    emitted_region, expected_outputs, prepare_families, prepared_text,
)


class CheckRunFamiliesTest(unittest.TestCase):
    def setUp(self):
        self.empty = FamilyRecord(10, 0, 0, 'early', (), ())
        self.split = FamilyRecord(11, 17, 11, 'early', (RunPort(11, 'in', 2, 200, 8),), (
            RunPort(11, 'out', 1, 201, 1), RunPort(11, 'out', 4, 202, 1),
            RunPort(11, 'out', 7, 1, 0),
        ))
        self.join = FamilyRecord(12, 16, 12, 'early', (
            RunPort(12, 'in', 0, 201, 1), RunPort(12, 'in', 5, 202, 1),
        ), (RunPort(12, 'out', 0, 203, 8),))
        self.selection = Selection((self.empty, self.split, self.join), {200: 8}, {
            (11, 1): False, (11, 4): True, (12, 0): False,
        })
        self.families = {
            0: FamilySpec('com_empty', lambda row, pins: {}, self.unused_reference),
            17: FamilySpec('com_splitter', lambda row, pins: {4: pins[2] >> 7, 1: pins[2] & 1},
                           self.unused_reference),
            16: FamilySpec('com_maker', lambda row, pins: {0: pins[0] | (pins[5] << 5)},
                           self.unused_reference),
        }

    @staticmethod
    def unused_reference(row, body):
        raise AssertionError('numeric tests must not use reference text')

    def test_numeric_lane_uses_observed_pins_and_real_net_links(self):
        self.assertEqual(expected_outputs(self.selection, [0x80], self.families), [0, 1, 32])
        self.assertEqual(expected_outputs(self.selection, [0x01], self.families), [1, 0, 1])

    def test_numeric_lane_rejects_config_output_as_a_value(self):
        self.families[17] = FamilySpec('com_splitter', lambda row, pins: {1: 0, 4: 0, 7: 0},
                                       self.unused_reference)
        with self.assertRaisesRegex(Rejected, 'wrong output pins'):
            expected_outputs(self.selection, [0], self.families)

    def test_saved_constants_use_fields_and_original_record_identity(self):
        config = SavedConstant(8, 1, -129)
        self.families[0] = replace(self.families[0],
                                   prepare=lambda archive, path, rows: {rows[0].index: config})
        archive = SimpleNamespace(exe_sha256='exe', board='fixture', session_id='s',
                                  pid=1, request_index=2, source_sha256='source')
        records = prepare_families(archive, Path(), (self.empty,), self.families)
        self.assertEqual(records[0].saved_constant, config)
        self.assertIn('\nsaved_constants 1\n10 0 8 1 -129\n',
                      prepared_text(archive, Selection(records, {}, {})))
        self.families[0] = replace(self.families[0],
                                   prepare=lambda archive, path, rows: {11: config})
        with self.assertRaisesRegex(Rejected, 'outside its family selection'):
            prepare_families(archive, Path(), (self.empty,), self.families)

    def test_native_results_allow_zero_output_records_but_reject_pin_substitution(self):
        output = 'RESULT 11 1 17\nRESULT 11 4 42\nRESULT 12 0 45\nlet runv45 = U8 (32)\n'
        self.assertEqual(emitted_region(output, self.selection),
                         (['let runv45 = U8 (32)'], [17, 42, 45]))
        with self.assertRaisesRegex(Rejected, 'output identity or order'):
            emitted_region(output.replace('RESULT 11 4', 'RESULT 11 7'), self.selection)
        with self.assertRaisesRegex(Rejected, 'extra native output mapping'):
            emitted_region(output + 'RESULT 12 4 46\n', self.selection)


if __name__ == '__main__':
    unittest.main()
