#!python3
"""Offline negatives for rand-1 identity, state, fixed windows and control grants."""

import copy
from datetime import datetime, timedelta, timezone
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

import evidence
import phase
import phase_save
import run

FIXTURE = Path(os.environ['TC_NONCPU_FIXTURE'])


class RandLiveEvidenceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.components, cls.wires, cls.expected = evidence.load_fixture(FIXTURE)

    def test_source_rejects_replaced_component(self):
        count = len(self.components)
        source = f'def get_component_count() Int {{ return {count} }}\n' + '\n'.join(
            f'// {index} {row["kind"]} 0 {row["id"]}'
            for index, row in enumerate(self.components, start=1))
        evidence.check_source(source, self.components)
        wrong = source.replace(str(self.components[1]['id']), '321')
        with self.assertRaisesRegex(ValueError, 'component identities differ'):
            evidence.check_source(wrong, self.components)

    def test_board_matches_pin_topology_through_resplit_wires(self):
        by_id = {row['id']: row for row in self.components}
        channels = []
        for (name, sink), edge, offset in zip(
                evidence.SIGNAL_SINKS, (((18, -3), (18, -2)), ((4, 4), (6, 4))),
                (100, 104), strict=True):
            source, = by_id[sink]['input_ids']
            channels.append(dict(name=name, source_id=source, sink_id=sink,
                                 ends=edge, bits=32, offset=offset))
        board = dict(pid=123, generation=3, wires=list(self.wires), channels=channels,
                     components=[[row['id'], evidence.KINDS[row['kind']], *row['pos']]
                                 for row in reversed(self.components)])
        self.assertEqual(evidence.check_board(board, self.components, 123), 3)
        # Split a saved branch and choose a different segment of the same net.
        edge = ((6, -4), (18, -4))
        board['wires'].remove(edge)
        board['wires'].extend([((6, -4), (9, -4)), ((18, -4), (9, -4))])
        board['wires'].append(((0, 0), (0, 0)))
        board['channels'][0]['ends'] = ((9, -4), (18, -4))
        self.assertEqual(evidence.check_board(board, self.components, 123), 3)

        wrong = copy.deepcopy(board)
        wrong['wires'].remove(((18, -3), (18, -2)))
        with self.assertRaisesRegex(ValueError, 'wire topology'):
            evidence.check_board(wrong, self.components, 123)
        wrong = copy.deepcopy(board)
        wrong['wires'].append(((18, -2), (6, -2)))
        with self.assertRaisesRegex(ValueError, 'multiple drivers'):
            evidence.check_board(wrong, self.components, 123)
        wrong = copy.deepcopy(board)
        wrong['channels'][0]['ends'] = ((4, 4), (6, 4))
        with self.assertRaisesRegex(ValueError, 'visible channel'):
            evidence.check_board(wrong, self.components, 123)
        wrong = copy.deepcopy(board)
        wrong['components'][0][0] = 123
        with self.assertRaisesRegex(ValueError, 'component identities'):
            evidence.check_board(wrong, self.components, 123)
        board['channels'][1]['offset'] = 102
        with self.assertRaisesRegex(ValueError, 'overlapping'):
            evidence.check_board(board, self.components, 123)

    def test_state_rejects_old_feedback_at_cycle_boundary(self):
        rows = [dict(cycle=target, stable_frames=3, visible=self.expected[str(target)]['visible'],
                     feedback=self.expected[str(target)]['word_state'])
                for target in evidence.TARGETS]
        proof = dict(pid=123, generation=3, reset_before=-1, reset_after=-1, checkpoints=rows)
        evidence.check_state(proof, self.expected, 123, 3)
        rows[-1]['feedback'] = rows[-2]['feedback']
        with self.assertRaisesRegex(ValueError, '4294967296'):
            evidence.check_state(proof, self.expected, 123, 3)

    def test_phase_proof_uses_commit_cache_and_explicit_refresh(self):
        phase_run = os.environ.get('TC_NONCPU_PHASE_RUN')
        if not phase_run:
            self.skipTest('TC_NONCPU_PHASE_RUN is required for captured phase regression')
        phase_run = Path(phase_run)
        source = phase_run / 'capture/compile-000001.si'
        self.assertEqual(phase.read_layout(source), (369, dict(zip(
            phase.PHASE_FIELDS, (302, 350, 358, 362, 366, 367), strict=True))))
        receipt = evidence.load(phase_run / 'phase.json')
        proof = evidence.load(phase_run / 'state.json')
        pid, generation = proof['pid'], proof['generation']
        report = phase.phase_report(receipt, self.expected, pid, generation)
        phase.check_phase_state(report, proof, pid, generation)
        self.assertFalse(report['targets'][3]['oracle_comparison']['wires_match_oracle'])
        self.assertTrue(report['after_explicit_refresh']['wires_match_oracle'])
        with self.assertRaisesRegex(ValueError, 'SDK'):
            evidence.check_state(proof, self.expected, pid, generation)
        mutations = (
            (('targets', 3, 'sdk_effective'), 'target boundary'),
            (('targets', 3, 'before_explicit_refresh', 'word_memory'), 'Delay commit or cache'),
            (('targets', 3, 'before_explicit_refresh', 'boot_cache'), 'Delay commit or cache'),
            (('after_explicit_refresh', 'feedback'), 'explicit refresh'),
        )
        for path, error in mutations:
            with self.subTest(path=path):
                wrong = copy.deepcopy(receipt)
                cell = wrong
                for key in path[:-1]:
                    cell = cell[key]
                cell[path[-1]] ^= 1
                report = phase.phase_report(wrong, self.expected, pid, generation)
                with self.assertRaisesRegex(ValueError, error):
                    phase.check_phase_state(report, proof, pid, generation)
        with TemporaryDirectory() as directory:
            wrong = Path(directory) / 'wrong.si'
            text = source.read_text(encoding='utf-8')
            wrong.write_text(text.replace('+ 362, value_8', '+ 358, value_8'), encoding='utf-8')
            with self.assertRaises(ValueError):
                phase.read_layout(wrong)

    def test_first_open_save_rejects_wire_record_changes(self):
        phase_run = os.environ.get('TC_NONCPU_PHASE_RUN')
        if not phase_run:
            self.skipTest('TC_NONCPU_PHASE_RUN is required for captured save regression')
        from cramjam import snappy

        phase_run = Path(phase_run)
        staged = phase_run / 'circuit.staged.data'
        opened = phase_run / 'circuit.after-open.data'
        source = phase_run / 'capture/compile-000001.si'
        report = phase_save.check_open_save(staged, opened, source)
        self.assertEqual(opened.read_bytes(), (phase_run / 'circuit.before-exit.data').read_bytes())
        self.assertEqual(report['header_changes']['clock_speed'], [0, 10_000_000])
        self.assertEqual(report['icon_bytes'], [0, 512])
        raw = bytearray(snappy.decompress_raw(opened.read_bytes()[1:]))
        raw[-6] ^= 1
        with TemporaryDirectory() as directory:
            wrong = Path(directory) / 'wrong.data'
            wrong.write_bytes(b'\x10' + bytes(snappy.compress_raw(raw)))
            with self.assertRaisesRegex(ValueError, 'changed rand-1 component, wire or metadata'):
                phase_save.check_open_save(staged, wrong, source)

    def sample_record(self):
        oracle = evidence.load_oracle(FIXTURE)
        rows = [dict(slot=i, t=i + .02, cycle=i * 1000000, hz=999000.0,
                     phase=i, read_span=.001) for i in range(1, 46)]
        cycle = 45_001_000
        expected = oracle.expected(cycle)
        paused = dict(cycle=cycle, stable_frames=3, visible=expected['visible'],
                      feedback=expected['word_state'])
        return dict(pid=123, generation=3, paused=paused, reset_cycle=-1,
                    clock_target_millihz=10_000_000_000, rows=rows), oracle

    def test_dual_readings_use_same_fixed_slots(self):
        samples, oracle = self.sample_record()
        scored = evidence.score(samples, 123, 3, oracle)
        self.assertEqual(scored['first']['slot'], 15)
        self.assertEqual(scored['last']['slot'], 45)
        self.assertEqual(scored['median_hz'], 999000)
        self.assertAlmostEqual(scored['cycle_hz'], 1000000)
        self.assertAlmostEqual(scored['cycle_fraction_of_target'], 0.1)

    def test_score_rejects_late_slot_stale_frequency_and_wrong_pause(self):
        samples, oracle = self.sample_record()
        wrong = copy.deepcopy(samples)
        wrong['rows'][14]['t'] += .20
        with self.assertRaisesRegex(ValueError, 'fixed slots'):
            evidence.score(wrong, 123, 3, oracle)
        wrong = copy.deepcopy(samples)
        for row in wrong['rows']:
            row['phase'] = 1
        with self.assertRaisesRegex(ValueError, 'fresh frequency'):
            evidence.score(wrong, 123, 3, oracle)
        samples['paused']['feedback'] ^= 1
        with self.assertRaisesRegex(ValueError, 'real output or feedback'):
            evidence.score(samples, 123, 3, oracle)

    def test_pair_deltas_reorient_ba_and_diagnose_noisy_aa(self):
        a = dict(median_hz=100, cycle_hz=200)
        b = dict(median_hz=104, cycle_hz=208)
        aa = [dict(first=a, second=a)] * 4
        ab = [dict(order=order, first=a if order == 'AB' else b,
                   second=b if order == 'AB' else a) for order in evidence.PAIRS]
        self.assertAlmostEqual(evidence.compare_pairs(aa, ab)['cycle_hz']['median_gain'], .04)
        aa[0] = dict(first=a, second=dict(median_hz=106, cycle_hz=200))
        with self.assertRaisesRegex(ValueError, 'above 5%'):
            evidence.compare_pairs(aa, ab)

    def test_grant_binds_output_and_expires(self):
        with TemporaryDirectory() as tmp:
            output = (Path(tmp) / 'run').resolve()
            grant = dict(scope=run.SCOPE, owner='reviewer', output=str(output),
                         expires_utc=(datetime.now(timezone.utc) + timedelta(minutes=5)).isoformat())
            run.verify_grant(grant, output, 120)
            with self.assertRaisesRegex(ValueError, 'different output'):
                run.verify_grant(grant, output.with_suffix('.other'), 120)
            with self.assertRaisesRegex(ValueError, 'expires'):
                run.verify_grant(grant, output, 600)


if __name__ == '__main__':
    unittest.main()
