"""等待阶段的离线判据：错板要说成错板，先空板后目标板不能被误拒。"""
import json
from pathlib import Path
import tempfile
import unittest

from services.bench_sim import BenchError
from tools import bench_sim


REFERENCE = (b'const #DATA_123 = Ptr 4096\n'
             b'const #RESET_DATA_123 = Ptr 8192\n'
             b'var value = U32 42\n')
OTHER_BOARD = b'var not_my_board = U1 1\n'


class FakeClock:
    def __init__(self):
        self.now = 0.0

    def __call__(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class WaitCaptureTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.evidence = Path(temp.name)
        self.clock = FakeClock()

    def record(self, kind, seq, raw, source=None, entry=2):
        path = self.evidence / f'{kind}-{seq:06d}'
        path.with_suffix('.bin').write_bytes(raw)
        if source is not None:
            path.with_suffix('.si').write_bytes(source)
        path.with_suffix('.json').write_text(
            json.dumps({'pid': 777, 'seq': seq, 'entry': entry}), encoding='ascii')

    def enter(self):
        (self.evidence / 'entered.txt').write_bytes(b'sandbox\n')

    def wait(self, grace=5.0):
        return bench_sim._wait_capture(
            self.evidence, 777, REFERENCE,
            clock=self.clock, pause=self.clock.sleep, grace=grace)

    def test_matching_first_capture_returns_without_waiting(self):
        self.enter()
        self.record('compile', 1, b'code', source=REFERENCE)
        self.record('jit', 1, b'code')
        proof = self.wait()
        self.assertEqual(proof.compile_seq, 1)
        self.assertEqual(self.clock.now, 0.0)

    def test_wrong_board_is_named_not_reported_as_timeout(self):
        self.enter()
        self.record('compile', 1, b'wrong code', source=OTHER_BOARD)
        self.record('jit', 1, b'wrong code')
        clock = FakeClock()
        started = clock()
        with self.assertRaisesRegex(BenchError, '电路') as raised:
            bench_sim._wait_capture(self.evidence, 777, REFERENCE,
                                    clock=clock, pause=clock.sleep, grace=5.0)
        self.assertLess(clock() - started, 60)
        self.assertNotIn('还没有进入 Sandbox', str(raised.exception))

    def test_empty_first_compile_then_the_expected_board_is_accepted(self):
        self.enter()
        self.record('compile', 1, b'empty code', source=OTHER_BOARD)
        self.record('jit', 1, b'empty code')
        clock = self.clock
        clock.sleep(1.0)
        self.record('compile', 2, b'target code', source=REFERENCE)
        self.record('jit', 2, b'target code')
        proof = bench_sim._wait_capture(self.evidence, 777, REFERENCE,
                                        clock=clock, pause=lambda _: clock.sleep(1.0),
                                        grace=30.0)
        self.assertEqual(proof.compile_seq, 2)

    def test_no_capture_at_all_is_a_menu_problem(self):
        clock = FakeClock()
        with self.assertRaisesRegex(BenchError, 'Sandbox'):
            bench_sim._wait_capture(self.evidence, 777, REFERENCE,
                                    clock=clock, pause=clock.sleep, grace=5.0)

    def test_native_failure_is_reported_immediately(self):
        self.enter()
        (self.evidence / 'failed.txt').write_bytes(b'compile receipt failed\n')
        with self.assertRaisesRegex(BenchError, '原生取证失败'):
            self.wait()


if __name__ == '__main__':
    unittest.main()
