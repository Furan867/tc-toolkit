"""Offline gates for describing and scoring a private SDK run."""

import csv
from hashlib import sha256
from pathlib import Path
import tempfile
import unittest

from services import sdk_bench_evidence as evidence
from tools.resident_board_control import benchmark


class AdoptionTest(unittest.TestCase):
    def setUp(self):
        folder = self.enterContext(tempfile.TemporaryDirectory())
        self.root = Path(folder)
        self.manifest = self.root / 'manifest.tsv'
        self.source = b'const #STATE = Ptr 12345\n'
        self.machine_code = b'binary'
        self.row = self.artifact('002', self.source, self.machine_code, 1)
        self.startup = [{'seq': '001', 'impl': 'ref'}]
        self.marker = self.root / 'jit-000003.json'
        self.marker.with_suffix('.bin').write_bytes(self.machine_code)
        evidence.save(self.marker, {'pid': 42, 'seq': 3, 'entry': 1})
        self.publish(self.row)

    def artifact(self, seq, source, code, entry):
        fields = {'impl': 'ours', 'stdlib': 'on', 'seq': seq, 'r2': hex(entry)}
        blob = (len(code) + 8 | 1 << 62).to_bytes(8, 'little') + code
        for key, suffix, data in (('src', 'si', source), ('out', 'bin', blob)):
            name = f'hook_{key}_{seq}.{suffix}'
            (self.root / name).write_bytes(data)
            fields.update({key: name, f'{key}_sha256': sha256(data).hexdigest(),
                           f'{key}_len': str(len(data))})
        return fields

    def publish(self, *rows):
        with self.manifest.open('w', encoding='utf-8', newline='') as stream:
            writer = csv.DictWriter(stream, fieldnames=self.row, delimiter='\t')
            writer.writeheader()
            writer.writerows([*self.startup, *rows])
        self.startup = evidence.manifest_rows(self.manifest)[:1]

    def match(self, expected, mode='ours', pid=42):
        return evidence.match_adoption(self.manifest, self.startup, self.marker, pid,
                                       expected, mode)

    def test_capture_and_expected_board_use_the_same_jit_pair(self):
        self.assertEqual(self.match(None), self.match(b'const #STATE = Ptr 67890\r\n'))
        source, proof = self.match(self.source)
        self.assertEqual(source, self.source)
        self.assertEqual(proof['manifest_row']['seq'], '002')

    def test_ignores_incomplete_manifest_row_while_polling(self):
        with self.manifest.open('a', encoding='utf-8') as stream:
            stream.write('003\tpartial')
        self.assertIsNotNone(self.match(self.source))

    def test_waits_for_latest_output_and_rejects_ambiguous_output(self):
        different = self.artifact('003', self.source, b'newest', 1)
        self.publish(self.row, different)
        self.assertIsNone(self.match(self.source))
        identical = self.artifact('003', self.source, self.machine_code, 1)
        self.publish(self.row, identical)
        with self.assertRaisesRegex(RuntimeError, '多条'):
            self.match(self.source)

    def test_rejects_wrong_board_backend_and_process(self):
        with self.assertRaisesRegex(RuntimeError, '预期的板'):
            self.match(b'wrong source')
        with self.assertRaisesRegex(RuntimeError, '不接受回退'):
            self.match(self.source, mode='ref')
        with self.assertRaisesRegex(RuntimeError, 'PID'):
            self.match(self.source, pid=43)


class MeasurementTest(unittest.TestCase):
    @staticmethod
    def samples():
        return [{'slot': i, 't': float(i), 'cycle': 100 + i * 10, 'hz': 10.,
                 'running': 1, 'speed_millihz': 100_000,
                 'activity': {'state_sha256': str(i)}} for i in range(4)]

    def test_recomputes_cycle_rate_from_fixed_window(self):
        summary = evidence.sample_summary(self.samples(), 1, 2, 100_000)
        self.assertEqual(summary['cycle_before'], 110)
        self.assertEqual(summary['cycle_after'], 130)
        self.assertEqual(summary['cycle_hz'], 10)

    def test_rejects_wrong_clock_stalled_state_and_disagreeing_readout(self):
        for changed, message in (({'speed_millihz': 200_000}, '时钟'),
                                 ({'activity': {'state_sha256': '1'}}, '状态变化'),
                                 ({'hz': float('nan')}, '主频')):
            with self.subTest(changed=changed):
                samples = self.samples()
                samples[2].update(changed)
                with self.assertRaisesRegex(RuntimeError, message):
                    evidence.sample_summary(samples, 1, 2, 100_000)

    def test_fetch_is_bound_to_distinct_rom_addresses(self):
        image = b'1234abcd'
        observations = [
            {'pc_byte_address': i, 'fetched_word': int.from_bytes(image[i:i + 4], 'little')}
            for i in (0, 4)
        ]
        self.assertEqual(len(evidence.program_matches(observations, image)), 2)
        with self.assertRaisesRegex(RuntimeError, '至少两个地址'):
            evidence.program_matches(observations[:1] * 3, image)

    def test_arm_rejects_old_hook_and_reserved_options(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            paths = {'dll': 'hook.dll', 'stdlib': 'stdlib.si', 'llvm': 'LLVM-C.dll'}
            for name in paths.values():
                (root / name).write_bytes(b'old')
            spec = root / 'arm.json'
            evidence.save(spec, paths | {'compiler': 'ours'})
            with self.assertRaisesRegex(RuntimeError, '私有 INI'):
                benchmark.read_arm(spec)
            evidence.save(spec, paths | {'compiler': 'ours', 'options': {'rewrite': 'on'}})
            with self.assertRaisesRegex(RuntimeError, '隔离配置'):
                benchmark.read_arm(spec)


if __name__ == '__main__':
    unittest.main()
