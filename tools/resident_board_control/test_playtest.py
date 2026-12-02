"""Check which compiler records can be attributed to a loaded JIT artifact."""

import json
from pathlib import Path
import tempfile
import unittest

from playtest import match_artifact


class MatchArtifactTest(unittest.TestCase):
    def write_marker(self, folder, kind, seq, *, pid=42, artifact=b'abc'):
        marker = folder / f'{kind}-{seq:06}.json'
        marker.write_text(json.dumps({'pid': pid, 'entry': 1, 'seq': seq}), encoding='utf-8')
        marker.with_suffix('.bin').write_bytes(artifact)
        if kind == 'compile':
            marker.with_suffix('.si').write_bytes(b'let v = 0\n')
        return marker

    def test_equal_artifact_from_fresh_compile_is_not_reuse(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            prior = self.write_marker(folder, 'compile', 1)
            fresh = self.write_marker(folder, 'compile', 2)
            jit = self.write_marker(folder, 'jit', 2)
            receipt = match_artifact(42, (fresh,), jit, (prior, fresh))
            self.assertEqual(receipt['status'], 'compiled')
            self.assertEqual(receipt['source'], 'compile-000002.si')

    def test_reuse_requires_a_unique_prior_match(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            prior = self.write_marker(folder, 'compile', 1)
            jit = self.write_marker(folder, 'jit', 2)
            self.assertEqual(match_artifact(42, (), jit, (prior,))['status'],
                             'reused-observed-output')
            duplicate = self.write_marker(folder, 'compile', 2)
            with self.assertRaisesRegex(RuntimeError, 'no unambiguous compiler output'):
                match_artifact(42, (), jit, (prior, duplicate))

    def test_fresh_compile_still_waiting_for_use_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            prior = self.write_marker(folder, 'compile', 1)
            fresh = self.write_marker(folder, 'compile', 2, artifact=b'def')
            jit = self.write_marker(folder, 'jit', 2)
            with self.assertRaisesRegex(RuntimeError, 'no unambiguous compiler output'):
                match_artifact(42, (fresh,), jit, (prior, fresh))

    def test_jit_from_different_pid_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            record = self.write_marker(folder, 'compile', 1)
            jit = self.write_marker(folder, 'jit', 1, pid=13)
            with self.assertRaisesRegex(RuntimeError, 'wrong JIT PID'):
                match_artifact(42, (record,), jit, (record,))


if __name__ == '__main__':
    unittest.main()
