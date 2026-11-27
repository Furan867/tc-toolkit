import hashlib
import json
from pathlib import Path
import tempfile
import unittest


SOURCE = (b'const #DATA_123 = Ptr 4096\n'
          b'const #RESET_DATA_123 = Ptr 8192\n'
          b'var same = Ptr 4096\n'
          b'var value = U32 42\n')
RELOCATED = SOURCE.replace(b'4096', b'12288').replace(b'8192', b'16384')


class BenchEvidenceTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.capture = Path(temp.name)

    def record(self, kind, seq, raw, *, pid=54321, entry=2, source=SOURCE):
        path = self.capture / f'{kind}-{seq:06d}'
        path.with_suffix('.bin').write_bytes(raw)
        if kind == 'compile':
            path.with_suffix('.si').write_bytes(source)
        path.with_suffix('.json').write_text(
            json.dumps({'pid': pid, 'seq': seq, 'entry': entry}), encoding='ascii',
        )

    def test_relocation_is_not_a_circuit_change_but_lost_alias_is(self):
        from services.bench_evidence import canonical_source

        self.assertEqual(canonical_source(SOURCE), canonical_source(RELOCATED))
        self.assertNotEqual(canonical_source(SOURCE), canonical_source(
            RELOCATED.replace(b'var same = Ptr 12288', b'var same = Ptr 13312'),
        ))
        self.assertNotEqual(canonical_source(SOURCE), canonical_source(
            RELOCATED.replace(b'U32 42', b'U32 43'),
        ))

    def test_pins_current_jit_entry_payload_and_source(self):
        from services.bench_evidence import match_live_capture

        self.record('compile', 1, b'menu code', source=b'var menu = U1 0\n')
        self.record('jit', 1, b'menu code')
        self.record('compile', 2, b'chip code', source=RELOCATED)
        self.record('jit', 2, b'chip code')
        proof = match_live_capture(self.capture, pid=54321, expected_source=SOURCE)
        self.assertEqual(proof.compile_seq, 2)
        self.assertEqual(proof.jit_seq, 2)
        self.assertEqual(proof.source, RELOCATED)

    def test_refuses_convenient_older_jit_if_the_latest_is_wrong(self):
        from services.bench_evidence import match_live_capture
        from services.bench_sim import BenchError

        self.record('compile', 1, b'chip code')
        self.record('jit', 1, b'chip code')
        for raw, pid, entry in [(b'stale code', 54321, 2), (b'chip code', 43210, 2),
                                (b'chip code', 54321, 3)]:
            with self.subTest(raw=raw, pid=pid, entry=entry):
                self.record('jit', 2, raw, pid=pid, entry=entry)
                with self.assertRaises(BenchError):
                    match_live_capture(self.capture, pid=54321, expected_source=SOURCE)

    def test_refuses_jit_superseded_by_a_newer_compile(self):
        from services.bench_evidence import match_live_capture
        from services.bench_sim import BenchError

        self.record('compile', 1, b'chip code')
        self.record('jit', 1, b'chip code')
        self.record('compile', 2, b'other code', source=b'var other = U1 0\n')
        with self.assertRaisesRegex(BenchError, '更新'):
            match_live_capture(self.capture, pid=54321, expected_source=SOURCE)

    def test_correct_artifact_for_wrong_board_is_not_accepted(self):
        from services.bench_evidence import match_live_capture
        from services.bench_sim import BenchError

        self.record('compile', 1, b'code', source=b'var not_my_board = U1 1\n')
        self.record('jit', 1, b'code')
        with self.assertRaisesRegex(BenchError, '电路'):
            match_live_capture(self.capture, pid=54321, expected_source=SOURCE)

    def test_identity_mismatch_is_not_retried_as_a_missing_board(self):
        from services.bench_evidence import CaptureMismatch, match_live_capture

        self.record('compile', 1, b'chip code', source=b'var not_my_board = U1 1\n')
        self.record('jit', 1, b'chip code')
        with self.assertRaises(CaptureMismatch) as caught:
            match_live_capture(self.capture, pid=54321, expected_source=SOURCE)
        proof = caught.exception.describe()
        self.assertEqual(proof['compile_seq'], 1)
        self.assertEqual(proof["jit_seq"], 1)
        self.assertEqual(proof['entry'], 2)
        self.assertEqual(proof['artifact_sha256'], hashlib.sha256(b'chip code').hexdigest())
        self.assertEqual(proof['source_sha256'],
                         hashlib.sha256(b'var not_my_board = U1 1\n').hexdigest())
        self.assertTrue(proof['source_path'].endswith('compile-000001.si'))

    def test_exit_time_empty_board_cannot_replace_the_pinned_capture(self):
        """退出前另编的空板不得顶掉采样前钉住的判据。"""
        from services.bench_evidence import match_live_capture
        from services.bench_sim import BenchError

        self.record('compile', 1, b'board code', source=RELOCATED)
        self.record('jit', 1, b'board code')
        self.assertEqual(
            match_live_capture(self.capture, pid=54321, expected_source=SOURCE).compile_seq, 1)
        empty = b'var empty = U1 0\n'
        self.record('compile', 2, b'empty board code', source=empty)
        self.record('jit', 2, b'empty board code')
        with self.assertRaisesRegex(BenchError, '电路|更新'):
            match_live_capture(self.capture, pid=54321, expected_source=SOURCE)

    def test_stage_signal_after_entering_but_before_compile(self):
        from services.bench_evidence import session_stage

        (self.capture / 'stage.json').write_text(json.dumps({
            'pid': 54321, 'button_calls': 5, 'sandbox_calls': 3, 'first_menu_ms': 1000,
            'sandbox_last_ms': 1100, 'attempted_ms': 5200, 'enter_failures': 0,
            'entered': 1, 'compile_seq': 0, 'jit_seq': 0,
        }), encoding='ascii')
        (self.capture / 'entered.txt').write_bytes(b'sandbox\n')
        self.assertEqual(session_stage(self.capture, 54321).phase, 'entered_no_compile')

    def test_addresses_come_from_this_source_and_its_setting_order(self):
        from services.bench_evidence import setting_addresses
        from services.bench_sim import BenchError

        raw = (b'var settings = Ptr 8192\r\n'
               b'type StateIndex Enum[sim_running, other, sim_cycle]\r\n')
        self.assertEqual(setting_addresses(raw), (8192 + 16, 8192))
        with self.assertRaises(BenchError):
            setting_addresses(raw.replace(b'other', b'sim_cycle'))

    def test_rom_must_match_reset_and_active_even_if_the_file_is_right(self):
        from services.bench_evidence import validate_ram
        from services.bench_sim import BenchError

        memory = {4096: b'ROM', 8192: b'ROM'}

        def read(address, size):
            return memory[address][:size]

        self.assertEqual(validate_ram(SOURCE, 123, b'ROM', read), 3)
        memory[4096] = bytes(3)
        with self.assertRaisesRegex(BenchError, 'DATA_123'):
            validate_ram(SOURCE, 123, b'ROM', read)
        with self.assertRaises(BenchError):
            validate_ram(SOURCE, 123, bytes(3), read)
        with self.assertRaises(BenchError):
            validate_ram(SOURCE, 456, b'ROM', read)


class BenchStageTest(unittest.TestCase):
    """Tell apart「没走到 Sandbox 菜单」与「进了板子却没有预期编译」。"""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.capture = Path(temp.name)

    def stage(self, **fields):
        data = {
            'pid': 54321, 'button_calls': 0, 'sandbox_calls': 0, 'element_count': 0,
            'first_menu_ms': 0, 'sandbox_last_ms': 0, 'attempted_ms': 0,
            'enter_failures': 0, 'entered': 0, 'compile_seq': 0, 'jit_seq': 0,
        }
        data.update(fields)
        (self.capture / 'stage.json').write_text(json.dumps(data), encoding='ascii')
        return data

    def phase(self, pid=54321):
        from services.bench_evidence import session_stage

        return session_stage(self.capture, pid)

    def test_missing_signal_is_not_reported_as_a_wrong_board(self):
        self.assertEqual(self.phase().phase, 'no_signal')

    def test_frames_without_the_sandbox_menu(self):
        self.stage(button_calls=13, element_count=4)
        stage = self.phase()
        self.assertEqual(stage.phase, 'no_menu')
        self.assertIn('菜单', stage.summary)
        self.assertEqual(stage.signals['button_calls'], 13)

    def test_no_frame_means_the_hook_never_ran(self):
        self.stage()
        self.assertEqual(self.phase().phase, 'no_frame')

    def test_menu_hit_but_the_delay_has_not_elapsed(self):
        self.stage(button_calls=2, sandbox_calls=1, first_menu_ms=1000, sandbox_last_ms=4999)
        stage = self.phase()
        self.assertEqual(stage.phase, 'menu_pending')
        self.assertIn('延迟', stage.summary)

    def test_the_delay_boundary_matches_the_native_rule(self):
        """4000 ms 是探针 bench_menu_delay_elapsed 的门槛；两边的边界必须一致。"""
        self.stage(button_calls=2, sandbox_calls=1, first_menu_ms=1000, sandbox_last_ms=5000)
        self.assertEqual(self.phase().phase, 'menu_idle')

    def test_entered_but_no_expected_compile_yet(self):
        self.stage(button_calls=2, sandbox_calls=1, attempted_ms=5100, entered=1)
        (self.capture / 'entered.txt').write_bytes(b'sandbox\n')
        stage = self.phase()
        self.assertEqual(stage.phase, 'entered_no_compile')
        self.assertIn('编译', stage.summary)

    def test_compile_without_jit_is_a_different_stage(self):
        self.stage(component_count=2, attempted_ms=5100, entered=1, compile_seq=1)
        (self.capture / 'entered.txt').write_bytes(b'sandbox\n')
        self.assertEqual(self.phase().phase, 'compiled_no_jit')

    def test_enter_failure_is_reported_as_such_not_as_a_wrong_board(self):
        self.stage(button_calls=2, sandbox_calls=1, attempted_ms=5100, enter_failures=1)
        stage = self.phase()
        self.assertEqual(stage.phase, 'enter_failed')
        self.assertIn('点击', stage.summary)

    def test_signal_from_another_process_is_refused(self):
        from services.bench_sim import BenchError

        self.stage(button_calls=1)
        with self.assertRaisesRegex(BenchError, 'PID'):
            self.phase(pid=43210)

    def test_signal_types_are_checked_before_use(self):
        from services.bench_sim import BenchError

        self.stage(button_calls='13')
        with self.assertRaises(BenchError):
            self.phase()

    def test_negative_timestamps_stay_rejected(self):
        """放宽验证会让真正的截断 bug 隐身，所以负数仍必须是错误。"""
        from services.bench_sim import BenchError

        for field in ('first_menu_ms', 'sandbox_last_ms', 'attempted_ms'):
            with self.subTest(field=field):
                self.stage(button_calls=1, **{field: -2134967296})
                with self.assertRaises(BenchError):
                    self.phase()

    def test_25_day_uptime_is_a_valid_receipt(self):
        """探针现在是 64 位毫秒；25 天的读取值必须被当成正常收据。"""
        twenty_five_days = 2_160_000_000
        self.stage(button_calls=9, sandbox_calls=2, first_menu_ms=twenty_five_days,
                   sandbox_last_ms=twenty_five_days + 4000,
                   attempted_ms=twenty_five_days + 4000, entered=1)
        (self.capture / 'entered.txt').write_bytes(b'sandbox\n')
        stage = self.phase()
        self.assertEqual(stage.phase, 'entered_no_compile')
        self.assertEqual(stage.signals['attempted_ms'], twenty_five_days + 4000)


if __name__ == '__main__':
    unittest.main()
