"""The native order parser is independent of SI, including no-code actions."""

import os
import shutil
import struct
import tempfile
import unittest
from pathlib import Path

from services.si_archive import (
    COMPILER_SHA,
    EXE_SHA,
    HEADER,
    STRIDE,
    Event,
    Rejected,
    parse_preorder_order,
    validate_stream,
)
from tools.check_si_emission_order import check_order, observe_mode
from tools.test_si_archive import COUNTER, RV32IM, replace_payload


def preorder_body(indices: tuple[int, ...]) -> bytes:
    count = len(indices)
    prefix = bytearray(216)
    struct.pack_into('<QQ', prefix, 24, count, int(bool(count)))
    struct.pack_into('<QQ', prefix, 24 + 0x80, count, int(bool(count)))
    return (bytes(prefix) + bytes(count * STRIDE) + b'TCORDER1'
            + struct.pack(f'<{count}q', *indices))


class PreorderOrderTest(unittest.TestCase):
    def test_native_order_retains_no_code_action(self):
        order = parse_preorder_order(preorder_body((3, 0, 2, 1)), record_count=4)
        self.assertEqual(order, (3, 0, 2, 1))
        source = (b'    // 3 com_static_value -9223372036854775808 0\n'
                  b'    var a = U8 1\n'
                  b'    // 0 com_none 0 0\n'
                  b'    // 2 com_custom 8 0 LATE UI label\n'
                  b'    halt()\n'
                  b'    // 1 com_and_bit 1 0\n'
                  b'    var b = U1 0\n')
        observed = observe_mode(source, [0, len(source)], [bytes(STRIDE)] * 4)
        self.assertEqual(observed['indices'], order)
        self.assertEqual(observed['negative_width'], [3])
        self.assertEqual(observed['no_code'], [
            {'annotation_position': 1, 'record_index': 0},
        ])

    def test_missing_and_malformed_preorder_order(self):
        valid = preorder_body((2, 0, 1))
        table_end = 216 + 3 * STRIDE
        cases = (
            (valid[:215], 3, '快照结构'),
            (valid, 2, '记录数不符'),
            (valid[:32] + bytes(8) + valid[40:], 3, '指针为空'),
            (valid[:table_end - 1], 3, '元件记录不完整'),
            (valid[:table_end], 3, '缺下标正文'),
            (valid[:table_end] + b'BADORDER' + valid[table_end + 8:], 3, '标记不符'),
            (valid[:-1], 3, '正文长度不符'),
            (valid + b'\0', 3, '正文长度不符'),
            (preorder_body((2, 0, 2)), 3, '下标重复'),
            (preorder_body((2, -1, 1)), 3, '下标越界'),
            (preorder_body((2, 3, 1)), 3, '下标越界'),
        )
        for body, count, message in cases:
            with self.subTest(case=message), self.assertRaisesRegex(Rejected, message):
                parse_preorder_order(body, record_count=count)

    def test_empty_native_order_requires_tag(self):
        body = preorder_body(())
        self.assertEqual(parse_preorder_order(body, record_count=0), ())
        with self.assertRaisesRegex(Rejected, '缺下标正文'):
            parse_preorder_order(body[:-8], record_count=0)

    def test_win64_writer_round_trip(self):
        stream = os.environ.get('TC_PREORDER_FIXTURE_STREAM')
        if stream is None:
            self.skipTest('Run preorder_order_fixture.c to supply the offline writer stream.')
        root = Path(stream)
        first = Event.parse((root / 'events.log').read_bytes().splitlines()[0], 1)
        _, windows, events = validate_stream(root, {
            'pid': first.pid,
            'session_id': first.session,
            'exe_sha256': EXE_SHA,
            'compiler_sha256': COMPILER_SHA,
        })
        self.assertEqual(set(windows), {1, 2})
        first_window = windows[1]
        entry = events[first_window['preorder_enter'].seq][HEADER.size:]
        self.assertEqual(len(entry), 216)
        preorder = events[first_window['preorder_return'].seq][HEADER.size:]
        self.assertEqual(preorder[216:216 + 4 * STRIDE:STRIDE], bytes((1, 2, 3, 4)))
        self.assertEqual(parse_preorder_order(preorder, record_count=4), (3, 0, 2, 1))
        empty = events[windows[2]['preorder_return'].seq][HEADER.size:]
        self.assertEqual(parse_preorder_order(empty, record_count=0), ())


class EmissionOrderArchiveTest(unittest.TestCase):
    def test_both_historical_windows_preserve_no_code_positions(self):
        cases = (
            (COUNTER, 'counter', 4, 53, 3, 1, 51, 0),
            (RV32IM, 'rv32im', 2, 692, 113, 96, 691, 10),
        )
        for root, board, request, records, refresh_empty, run_empty, none_at, negative in cases:
            with self.subTest(board=board):
                if not root.is_dir():
                    self.skipTest(f'missing capture: {root}')
                receipt = root / 'collect.json'
                observed = check_order(root, receipt, board, request, observe_only=True)
                self.assertEqual(observed['verdict'], 'observations_only')
                self.assertEqual(observed['order_trailer_bytes'], 0)
                self.assertNotIn('native_indices', observed)
                modes = observed['mode_observations']
                self.assertEqual(modes['refresh']['annotation_order_sha256'],
                                 modes['run']['annotation_order_sha256'])
                for role, count in (('refresh', refresh_empty), ('run', run_empty)):
                    mode = modes[role]
                    self.assertEqual(mode['annotation_count'], records)
                    self.assertEqual(mode['without_annotation'], [])
                    self.assertEqual(len(mode['no_code']), count)
                    self.assertEqual(len(mode['negative_width']), negative)
                    self.assertIn({'annotation_position': none_at, 'record_index': 0},
                                  mode['no_code'])
                with self.assertRaisesRegex(Rejected, '缺下标正文'):
                    check_order(root, receipt, board, request, observe_only=False)

    def test_rehashed_permutation_is_rejected_when_observations_disagree(self):
        if not COUNTER.is_dir():
            self.skipTest(f'missing capture: {COUNTER}')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'counter'
            shutil.copytree(COUNTER, root)
            preorder = (root / 'e-36.bin').read_bytes()
            alternate = b'TCORDER1' + struct.pack('<53q', *range(53))
            replace_payload(root, 36, preorder + alternate)
            with self.assertRaisesRegex(Rejected, '与 refresh 注释顺序不符'):
                check_order(root, root / 'collect.json', 'counter', 4, observe_only=False)


if __name__ == '__main__':
    unittest.main()
