import copy
import json
from pathlib import Path
import tempfile
import unittest


GAME = 'a' * 64
WORKLOAD = 'b' * 64
KEPT = (3.0e6, 4.0e6, 5.0e6)
AFTER_KEPT = (4.0e6, 5.0e6, 6.0e6)
SPACING = 0.5


def run_doc(*, warmup_hz=(1.0e6, 2.0e6), kept=KEPT, cycle_before=1000, cycle_after=7000,
            elapsed_seconds=8.0):
    hz = (*warmup_hz, *kept)
    return {
        'version': 1,
        'status': 'ok',
        'game_sha256': GAME,
        'workload_sha256': WORKLOAD,
        'warmup': len(warmup_hz),
        'samples': [{'t': index * 0.5, 'hz': value} for index, value in enumerate(hz)],
        'cycle_before': cycle_before,
        'cycle_after': cycle_after,
        'elapsed_seconds': elapsed_seconds,
    }


class BenchCompareTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.before = run_doc()
        self.after = run_doc(kept=AFTER_KEPT, cycle_before=2000, cycle_after=11000)

    def save(self, before=None, after=None, *, name='run.json', encoding='utf-8'):
        paths = []
        for label, document in (('before', self.before if before is None else before),
                                ('after', self.after if after is None else after)):
            path = self.root / f'{label}-{name}'
            path.write_text(json.dumps(document), encoding=encoding)
            paths.append(path)
        return paths

    def compare(self, before=None, after=None):
        from services.bench_compare import compare_runs

        return compare_runs(*self.save(before, after))

    def assert_rejects(self, before=None, after=None, pattern=None):
        from services.bench_sim import BenchError

        with self.assertRaisesRegex(BenchError, pattern or ''):
            self.compare(before, after)

    def test_recomputes_median_and_cycle_rate_over_the_timed_tick_interval(self):
        self.after['elapsed_seconds'] = 9.0
        result = self.compare()
        self.assertEqual(sorted(result), ['after', 'before', 'delta_pct'])
        elapsed = {'before': 8.0, 'after': 9.0}
        for name, kept, cycles, spread in (('before', KEPT, 6000, 50.0),
                                           ('after', AFTER_KEPT, 9000, 40.0)):
            with self.subTest(name=name):
                self.assertEqual(sorted(result[name]), ['cycle_hz', 'median_hz', 'spread_pct'])
                self.assertAlmostEqual(result[name]['median_hz'], kept[1])
                self.assertAlmostEqual(result[name]['spread_pct'], spread)
                self.assertAlmostEqual(result[name]['cycle_hz'], cycles / elapsed[name])
        self.assertAlmostEqual(result['delta_pct'], 25.0)
        json.dumps(result)

    def test_one_changed_raw_point_moves_only_that_run(self):
        baseline = self.compare()
        changed = copy.deepcopy(self.after)
        result = self.compare(after=changed)
        self.assertEqual(result['before'], baseline['before'])
        self.assertEqual(result['after'], baseline['after'])
        self.assertEqual(result['delta_pct'], baseline['delta_pct'])
        changed['samples'][-1]['hz'] = 4.5e6
        moved = self.compare(after=changed)
        self.assertEqual(moved['before'], baseline['before'])
        self.assertAlmostEqual(moved['after']['median_hz'], 4.5e6)
        self.assertAlmostEqual(moved['after']['spread_pct'], 22.222222, places=5)
        self.assertAlmostEqual(moved['after']['cycle_hz'], baseline['after']['cycle_hz'])
        self.assertNotEqual(moved['delta_pct'], baseline['delta_pct'])

    def test_does_not_read_warmup_points_as_results(self):
        result = self.compare()
        self.assertAlmostEqual(result['before']['median_hz'], 4.0e6)
        shifted = copy.deepcopy(self.before)
        shifted['samples'][0]['hz'] = 1.0e9
        self.assertEqual(self.compare(before=shifted)['before'], result['before'])
        shifted['warmup'] = 0
        unheated = copy.deepcopy(self.after)
        unheated['warmup'] = 0
        self.assertNotEqual(self.compare(before=shifted, after=unheated)['before'],
                            result['before'])

    def test_refuses_a_different_game_or_workload(self):
        for key, value in (('workload_sha256', 'c' * 64), ('game_sha256', 'c' * 64)):
            with self.subTest(key=key):
                after = copy.deepcopy(self.after)
                after[key] = value
                self.assert_rejects(after=after)

    def test_refuses_blocked_or_wrong_version(self):
        for key, value in (('status', 'blocked'), ('status', 'BLOCKED'), ('status', 'partial'),
                           ('version', 2), ('version', True)):
            with self.subTest(key=key, value=value):
                before = copy.deepcopy(self.before)
                before[key] = value
                self.assert_rejects(before=before)

    def test_refuses_missing_or_malformed_fields(self):
        for key in ('version', 'status', 'game_sha256', 'workload_sha256', 'warmup',
                    'samples', 'cycle_before', 'cycle_after', 'elapsed_seconds'):
            with self.subTest(key=key):
                after = copy.deepcopy(self.after)
                del after[key]
                self.assert_rejects(after=after)
        for value in ('A' * 63, 'g' * 64, '', 1):
            with self.subTest(value=value):
                before = copy.deepcopy(self.before)
                before['workload_sha256'] = value
                self.assert_rejects(before=before)

    def test_refuses_non_increasing_time_or_wrong_sample_shape(self):
        for index, mutate in ((3, lambda s: s.__setitem__('t', 0.0)),
                              (4, lambda s: s.__setitem__('t', 1.5)),
                              (3, lambda s: s.pop('t')),
                              (4, lambda s: s.pop('hz')),
                              (2, lambda s: s.__setitem__('hz', 'fast'))):
            with self.subTest(index=index):
                after = copy.deepcopy(self.after)
                mutate(after['samples'][index])
                self.assert_rejects(after=after)
        for samples in ([], {'t': 0.0, 'hz': 1.0}):
            with self.subTest(samples=samples):
                after = copy.deepcopy(self.after)
                after['samples'] = samples
                self.assert_rejects(after=after)

    def test_refuses_non_finite_or_non_positive_samples(self):
        for value in (0.0, -1.0, float('nan'), float('inf')):
            with self.subTest(value=value):
                after = copy.deepcopy(self.after)
                after['samples'][3]['hz'] = value
                self.assert_rejects(after=after)

    def test_refuses_backwards_or_non_positive_cycles(self):
        for key, value in (('cycle_after', 1000), ('cycle_after', 500), ('cycle_after', 0),
                           ('cycle_before', -1), ('cycle_before', 1.5),
                           ('cycle_after', 11000.0), ('elapsed_seconds', 0.0),
                           ('elapsed_seconds', -2.0), ('elapsed_seconds', float('nan'))):
            with self.subTest(key=key, value=value):
                before = copy.deepcopy(self.before)
                before[key] = value
                self.assert_rejects(before=before)

    def test_refuses_truncated_or_misaligned_windows(self):
        cases = []
        short = copy.deepcopy(self.after)
        short['samples'] = short['samples'][:4]
        short['warmup'] = 2
        cases.append(('too few kept points', short))
        warmup = copy.deepcopy(self.after)
        warmup['warmup'] = 3
        cases.append(('warmup differs', warmup))
        dropped = copy.deepcopy(self.after)
        del dropped['samples'][-1]
        cases.append(('kept count differs', dropped))
        for label, after in cases:
            with self.subTest(label=label):
                self.assert_rejects(after=after)

    def test_refuses_warmup_that_eats_the_window(self):
        for warmup in (-1, 4, 5, 2.0, True):
            with self.subTest(warmup=warmup):
                after = copy.deepcopy(self.after)
                after['warmup'] = warmup
                self.assert_rejects(after=after)

    def test_refuses_unreadable_json(self):
        from services.bench_sim import BenchError

        path = self.root / 'broken.json'
        path.write_text('{"version": 1,', encoding='utf-8')
        other = self.save()[1]
        with self.assertRaises(BenchError):
            from services.bench_compare import compare_runs

            compare_runs(path, other)


if __name__ == '__main__':
    unittest.main()
