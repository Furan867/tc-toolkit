"""Byte-boundary checks for the archived RV32IM run replacement."""

import unittest

from check_rv32im_archive import check_candidate


class CandidateBoundaryTest(unittest.TestCase):
    source = b'prefix\r\nrun\r\nsuffix\r\n'
    run_span = (8, 13)

    def test_original_and_length_changing_run(self):
        check_candidate(self.source, self.run_span, self.source)
        check_candidate(self.source, self.run_span, b'prefix\r\nlonger run\r\nsuffix\r\n')

    def test_prefix_suffix_and_line_endings_are_byte_exact(self):
        for candidate in (
            b'Prefix\r\nrun\r\nsuffix\r\n',
            b'prefix\r\nrun\r\nSuffix\r\n',
            self.source.replace(b'\r\n', b'\n'),
        ):
            with self.subTest(candidate=candidate), self.assertRaises(ValueError):
                check_candidate(self.source, self.run_span, candidate)

    def test_prefix_and_suffix_cannot_overlap(self):
        with self.assertRaises(ValueError):
            check_candidate(b'abcRUNbcd', (3, 6), b'abcd')
