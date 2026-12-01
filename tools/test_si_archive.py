"""Check both reviewed run exports against their read-only source archives."""

import json
import os
import shutil
import struct
import tempfile
import unittest
from pathlib import Path

from services.circuit_graph import parse_archive
from services.si_archive import (
    HEADER,
    STRIDE,
    Rejected,
    export_run_archive,
    sha,
)

TC_ROOT = Path(os.environ.get(
    'TC_TOOLKIT_ROOT', str(Path(__file__).resolve().parents[1]),
))
COUNTER = TC_ROOT / 'tmp/si-feedback/counter-v6-02b/request'
RV32IM = TC_ROOT / 'tmp/si-feedback/rv32im-v6-02/request'


def replace_payload(root: Path, seq: int, new: bytes) -> None:
    name = f'e-{seq}.bin'
    path = root / name
    old = path.read_bytes()
    path.write_bytes(new)
    log_path = root / 'events.log'
    log = log_path.read_bytes()
    old_fields = f'bytes={len(old)} sha={sha(old)} file={name}'.encode()
    new_fields = f'bytes={len(new)} sha={sha(new)} file={name}'.encode()
    if log.count(old_fields) != 1:
        raise AssertionError(f'missing or ambiguous event {seq}')
    log_path.write_bytes(log.replace(old_fields, new_fields))


class RunArchiveTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for root in (COUNTER, RV32IM):
            if not root.is_dir():
                raise unittest.SkipTest(f'missing capture: {root}')

    def test_export_run_archive_binds_both_requests(self):
        cases = (
            (COUNTER, 'counter', 4, 37, 53, 147, (52542, 63724)),
            (RV32IM, 'rv32im', 2, 15, 692, 1913, (247881, 356002)),
        )
        for root, board, request, generate_seq, records, pins, span in cases:
            with self.subTest(board=board):
                exported = export_run_archive(
                    root, board=board, request_index=request,
                )
                receipt = json.loads((root / 'collect.json').read_bytes())
                self.assertEqual(exported.board, board)
                self.assertEqual(exported.request_index, request)
                self.assertEqual(exported.exe_sha256, receipt['exe_sha256'])
                self.assertEqual(
                    exported.compiler_sha256, receipt['compiler_sha256'],
                )
                self.assertEqual(exported.session_id, receipt['session_id'])
                self.assertEqual(exported.pid, receipt['pid'])
                source = (root / 'request.si').read_bytes()
                self.assertEqual(exported.source, source)
                self.assertEqual(exported.source_sha256, sha(source))
                generate = (root / f'e-{generate_seq}.bin').read_bytes()
                self.assertEqual(exported.generate_sha256, sha(generate))
                table = generate[HEADER.size + 96:][:records * STRIDE]
                self.assertEqual(len(exported.records), records)
                self.assertEqual(b''.join(exported.records), table)
                self.assertEqual(len(exported.ports), pins)
                self.assertEqual(exported.run_span, span)
                run_after = (root / f'e-{generate_seq + 4}.bin').read_bytes()
                run_before = (root / f'e-{generate_seq + 3}.bin').read_bytes()
                self.assertEqual(source[:span[1]], run_after[HEADER.size:])
                before_prefix_at = HEADER.size + 24 + len(table)
                self.assertEqual(source[:span[0]], run_before[before_prefix_at:])
                self.assertEqual(exported.preorder_index_count, records)
                self.assertFalse(exported.preorder_indices_saved)

    def test_export_run_archive_ports_match_graph(self):
        graph = parse_archive(RV32IM, 'rv32im')
        exported = export_run_archive(RV32IM, board='rv32im', request_index=2)
        keys = ('node', 'direction', 'pin', 'net', 'bits')
        self.assertEqual(
            [(port.record_index, port.direction, port.pin, port.net, port.bits)
             for port in exported.ports],
            [tuple(port[key] for key in keys) for port in graph['ports']],
        )

    def test_export_run_archive_rejects_wrong_request_or_board(self):
        cases = ((COUNTER, 'counter', 2), (RV32IM, 'counter', 4))
        for root, board, request in cases:
            with self.subTest(board=board, request=request):
                with self.assertRaises(Rejected):
                    export_run_archive(
                        root, board=board, request_index=request,
                    )

    def test_export_run_archive_rejects_wrong_build_and_saved_index(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'request'
            shutil.copytree(COUNTER, root)
            capture = root / 'collect.json'
            original = capture.read_bytes()
            wrong_build = json.loads(original)
            wrong_build['compiler_sha256'] = '0' * 64
            capture.write_text(json.dumps(wrong_build), encoding='utf-8')
            with self.assertRaisesRegex(Rejected, '构建指纹'):
                export_run_archive(root, board='counter', request_index=4)
            capture.write_bytes(original)
            index = root / 'request.json'
            changed = json.loads(index.read_bytes())
            changed['request_index'] = 2
            index.write_text(json.dumps(changed), encoding='utf-8')
            with self.assertRaisesRegex(Rejected, '归档索引'):
                export_run_archive(root, board='counter', request_index=4)

    def test_export_run_archive_rejects_rehashed_emitter_table(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'request'
            shutil.copytree(COUNTER, root)
            blob = bytearray((root / 'e-40.bin').read_bytes())
            blob[HEADER.size + 24 + 1] ^= 1
            replace_payload(root, 40, bytes(blob))
            with self.assertRaisesRegex(Rejected, 'run 元件表'):
                export_run_archive(root, board='counter', request_index=4)

    def test_export_run_archive_rejects_rehashed_bad_ports(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'request'
            shutil.copytree(RV32IM, root)
            blob = bytearray((root / 'e-15.bin').read_bytes())
            at = HEADER.size + 96 + 692 * STRIDE
            struct.pack_into('<B', blob, at + 4, 2)
            replace_payload(root, 15, bytes(blob))
            with self.assertRaisesRegex(Rejected, '端口方向'):
                export_run_archive(root, board='rv32im', request_index=2)

    def test_export_run_archive_rejects_rehashed_shortened_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'request'
            shutil.copytree(COUNTER, root)
            after = (root / 'e-41.bin').read_bytes()
            cut = after.rindex(b'\n', 0, -1) + 1
            replace_payload(root, 41, after[:cut])
            with self.assertRaisesRegex(Rejected, '已核归档'):
                export_run_archive(root, board='counter', request_index=4)


if __name__ == '__main__':
    unittest.main()
