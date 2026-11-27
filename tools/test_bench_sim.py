import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from libs.paths import REPO_ROOT


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class BenchPlanTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        game = self.root / 'game'
        game.mkdir()
        for name in ('asset', 'campaign', 'translations'):
            directory = game / name
            directory.mkdir()
            (directory / 'test.txt').write_text(name, encoding='ascii')
        for name in ('game_engine.dll', 'libgcc_s_seh-1.dll', 'libwinpthread-1.dll',
                     'soft_oal.dll', 'steam_api64.dll'):
            (game / name).write_bytes(b'runtime')
        (game / 'Turing Complete.exe').write_bytes(b'game executable')
        (self.root / 'original.dll').write_bytes(b'reference')
        (self.root / 'board.data').write_bytes(b'board A')
        (self.root / 'other.data').write_bytes(b'board B')
        (self.root / 'rom.bin').write_bytes(b'ROM')
        self.case_file = self.root / 'case.json'
        self.run_dir = self.root / 'runs' / 'first'
        self.rom_destination = 'architecture/Default/sandbox/123.bin'
        self.case = {
            'version': 1,
            'game': 'game',
            'exe_sha256': sha(b'game executable'),
            'compiler': 'original.dll',
            'compiler_sha256': sha(b'reference'),
            'board': 'board.data',
            'board_sha256': sha(b'board A'),
            'assets': {self.rom_destination: {'file': 'rom.bin', 'sha256': sha(b'ROM')}},
        }

    def save(self):
        self.case_file.write_text(json.dumps(self.case), encoding='utf-8')

    def cli(self, label):
        return subprocess.run(
            [sys.executable, str(REPO_ROOT / 'tools' / 'bench_sim.py'), 'plan',
             '--case', str(self.case_file), '--label', label],
            cwd=self.root, capture_output=True, text=True, encoding='utf-8',
        )

    def test_cli_plan_is_read_only_and_switches_board(self):
        self.save()
        label = 'plan-test-' + self.root.name
        a = self.cli(label)
        self.assertEqual(a.returncode, 0, a.stderr)
        first = json.loads(a.stdout)
        self.assertFalse(Path(first['run_dir']).parent.joinpath(label).exists())
        self.case.update(board='other.data', board_sha256=sha(b'board B'))
        self.save()
        b = self.cli(label)
        self.assertEqual(b.returncode, 0, b.stderr)
        second = json.loads(b.stdout)
        self.assertEqual(second['board']['sha256'], sha(b'board B'))
        self.assertNotEqual(first['board']['source'], second['board']['source'])
        self.assertEqual(second['settings']['setting_window_mode'], 'true')
        self.assertEqual(second['settings']['setting_language'], 'Chinese (Simplified)')

    def test_cli_rejects_label_that_steps_out_of_scratch(self):
        self.save()
        result = self.cli('../outside')
        self.assertEqual(result.returncode, 2)
        self.assertIn('label', result.stderr)

    def test_rejects_changed_board_rom_dll_and_exe(self):
        from services.bench_sim import BenchError, make_plan

        self.save()
        for name in ('board.data', 'rom.bin', 'original.dll', 'game/Turing Complete.exe'):
            with self.subTest(name=name):
                path = self.root / name
                original = path.read_bytes()
                path.write_bytes(b'not the requested file')
                with self.assertRaisesRegex(BenchError, 'SHA-256'):
                    make_plan(self.case_file, self.run_dir)
                self.assertFalse(self.run_dir.exists())
                path.write_bytes(original)

    def test_asset_cannot_escape_or_alias_board_on_windows(self):
        from services.bench_sim import BenchError, make_plan

        for name in ('../settings.txt', 'C:/settings.txt', 'architecture/default/CIRCUIT.DATA',
                     'architecture/Default/aux.bin', 'architecture/Default/circuit.data.'):
            with self.subTest(name=name):
                self.case['assets'] = {name: {'file': 'rom.bin', 'sha256': sha(b'ROM')}}
                self.save()
                with self.assertRaises(BenchError):
                    make_plan(self.case_file, self.run_dir)

    def test_no_existing_run_or_inputs_from_output_tree(self):
        from services.bench_sim import BenchError, make_plan

        self.save()
        self.run_dir.mkdir(parents=True)
        with self.assertRaisesRegex(BenchError, '已存在'):
            make_plan(self.case_file, self.run_dir)

    def test_prepare_reuses_plan_and_writes_only_private_game_and_profile(self):
        from services.bench_sim import BenchError, make_plan, prepare

        self.save()
        plan = make_plan(self.case_file, self.run_dir)
        prepare(plan)
        game = self.run_dir / 'game'
        roaming = self.run_dir / 'home' / 'AppData' / 'Roaming' / 'Turing Complete'
        self.assertEqual((game / 'compile.dll').read_bytes(), b'reference')
        self.assertEqual((game / 'campaign' / 'test.txt').read_bytes(), b'campaign')
        self.assertEqual((roaming / 'schematics' / self.rom_destination).read_bytes(), b'ROM')
        self.assertEqual((roaming / 'schematics/architecture/Default/circuit.data').read_bytes(),
                         b'board A')
        settings = (roaming / 'settings.txt').read_text(encoding='ascii')
        self.assertIn('setting_window_mode = true\n', settings)
        self.assertIn('setting_language = Chinese (Simplified)\n', settings)
        self.assertEqual((self.root / 'board.data').read_bytes(), b'board A')
        self.assertEqual((self.root / 'original.dll').read_bytes(), b'reference')
        self.assertFalse((self.root / 'game' / 'compile.dll').exists())
        with self.assertRaisesRegex(BenchError, '已存在'):
            prepare(plan)

    def test_program_proof_uses_the_pinned_mapped_image(self):
        from services.bench_sim import make_plan, prepare

        expected = self.root / 'reference.si'
        expected.write_bytes(b'expected source')
        self.case['expected_source'] = {
            'file': 'reference.si', 'sha256': sha(b'expected source'),
        }
        self.case['program'] = {
            'memory_id': 123, 'pc_offset': 16, 'instruction_offset': 24,
            'pc_mask': 1023,
        }
        self.save()
        plan = make_plan(self.case_file, self.run_dir)
        prepare(plan)
        self.assertEqual(plan.program.image.sha256, sha(b'ROM'))
        self.assertEqual(plan.program.pc_offset, 16)
        self.assertEqual((self.run_dir / 'expected.si').read_bytes(), b'expected source')

    def test_program_without_the_mapped_image_is_rejected(self):
        from services.bench_sim import BenchError, make_plan

        self.case['program'] = {
            'memory_id': 999, 'pc_offset': 16, 'instruction_offset': 24,
            'pc_mask': 1023,
        }
        self.save()
        with self.assertRaisesRegex(BenchError, '999.bin'):
            make_plan(self.case_file, self.run_dir)

    def test_prepare_refuses_an_input_replaced_after_planning(self):
        from services.bench_sim import BenchError, make_plan, prepare

        self.save()
        plan = make_plan(self.case_file, self.run_dir)
        (self.root / 'rom.bin').write_bytes(b'changed ROM')
        with self.assertRaisesRegex(BenchError, 'SHA-256'):
            prepare(plan)
        self.assertFalse(self.run_dir.exists())


if __name__ == '__main__':
    unittest.main()
