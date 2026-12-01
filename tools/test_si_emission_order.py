"""The native order parser is independent of SI, including no-code actions."""

import os
import struct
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
from tools.check_si_emission_order import observe_mode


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


if __name__ == '__main__':
    unittest.main()
