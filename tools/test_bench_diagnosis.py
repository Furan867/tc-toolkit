"""失败档的归因顺序：身份结论不能被诊断环节的意外盖掉。"""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from services.bench_sim import BenchError, make_plan
from tools import bench_sim


class DiagnosisTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.plan = self.make_plan()
        self.evidence = self.plan.run_dir / 'evidence'
        self.evidence.mkdir(parents=True)

    def make_plan(self):
        """最小可用的 Plan：这些用例只跑失败档的收尾逻辑，不启动游戏。"""
        from services.bench_sim import InputFile, Plan

        run_dir = self.root / 'run'
        digest = '0' * 64
        item = InputFile(self.root / 'f', digest, Path('game/f'))
        return Plan(self.root / 'case.json', run_dir, self.root, item, item, item, (), (), item, None)

    def mismatch(self):
        from services.bench_evidence import CaptureMismatch, LiveCapture

        capture = LiveCapture(pid=58572, compile_seq=1, jit_seq=1, entry=8495,
                              source=b'var not_my_board = U1 1\n', artifact_sha256='a' * 64)
        return CaptureMismatch('实际加载的电路与预期 Simplex 不同', capture,
                               self.evidence / 'compile-000001.si')

    def test_diagnosis_failure_does_not_replace_the_identity_conclusion(self):
        with patch.object(bench_sim, 'session_stage', side_effect=BenchError('坏收据')):
            bench_sim._write_diagnosis(self.plan, self.evidence, 58572, self.mismatch())
        record = json.loads((self.plan.run_dir / 'diagnosis.json').read_text(encoding='utf-8'))
        self.assertEqual(record['phase'], 'identity_mismatch')
        self.assertEqual(record['pid'], 58572)
        self.assertEqual(record['paired']['compile_seq'], 1)
        self.assertNotIn('signals', record, '读不出信号就不该伪造一组')
        self.assertIn('坏收据', record['signals_error'])

    def test_identity_conclusion_survives_even_if_the_file_cannot_be_written(self):
        target = self.plan.run_dir / 'diagnosis.json'
        target.mkdir()
        bench_sim._write_diagnosis(self.plan, self.evidence, 58572, self.mismatch())
        self.assertTrue(target.is_dir(), '写入失败也不得抛进拒绝路径')

    def test_plain_bench_error_keeps_its_own_reason(self):
        with patch.object(bench_sim, 'session_stage', side_effect=BenchError('坏收据')):
            bench_sim._write_diagnosis(self.plan, self.evidence, 58572)
        record = json.loads((self.plan.run_dir / 'diagnosis.json').read_text(encoding='utf-8'))
        self.assertEqual(record['phase'], 'signals_unreadable')
        self.assertIn('坏收据', record['signals_error'])


if __name__ == '__main__':
    unittest.main()
