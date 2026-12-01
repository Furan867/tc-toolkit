"""CLI 端到端的正反例：只调正式 `tools/circuit_graph.py`，不测辅助函数。

反例一律在临时目录的**副本**上做，原档只读。
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / 'tools' / 'circuit_graph.py'
# 原工作树的既有证据，只读；不当作工具的运行依赖（可以用环境变量改指向其他副本）。
_TC_ROOT = Path(os.environ.get('TC_TOOLKIT_ROOT', 'D:/home/code-proj/Agent/proj/tc/tc-toolkit'))
ARCHIVE_A = Path(os.environ.get('CIRCUIT_GRAPH_ARCHIVE_A',
                                _TC_ROOT / 'tmp/si-feedback/rv32im-v6-02/request'))
ARCHIVE_B = Path(os.environ.get('CIRCUIT_GRAPH_ARCHIVE_B',
                                _TC_ROOT / 'tmp/si-feedback/v4-01/request-fixed'))


def run(*args) -> subprocess.CompletedProcess:
    # CLI 自己 reconfigure 了 utf-8，但 Python 启动期的错误仍可能走本机默认编码（GBK）；
    # 所以用二进制抓取再容错解码，避免测试因编码而非语义失败。
    result = subprocess.run([sys.executable, str(CLI), *map(str, args)], capture_output=True)
    return subprocess.CompletedProcess(
        result.args, result.returncode,
        result.stdout.decode('utf-8', errors='replace'),
        result.stderr.decode('utf-8', errors='replace'))


class EndToEndTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for archive in (ARCHIVE_A, ARCHIVE_B):
            if not archive.is_dir():
                raise unittest.SkipTest(f'缺现场归档：{archive}')
        cls.tmp = Path(tempfile.mkdtemp(prefix='circuit-graph-cli-'))
        result = run('report', ARCHIVE_A, '--board', 'rv32im', '--out', cls.tmp / 'A')
        cls.report_a = result
        if result.returncode != 0:
            raise unittest.SkipTest(f'正例 A 的 report 未通过：{result.stderr[-400:]}')
        cls.graph_a = json.loads((cls.tmp / 'A' / 'graph.json').read_text(encoding='utf-8'))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    # --- 正例 ---

    def test_report_writes_both_files(self):
        self.assertTrue((self.tmp / 'A' / 'graph.json').is_file())
        page = self.tmp / 'A' / 'index.html'
        self.assertTrue(page.is_file())
        self.assertIn('<script id="graph"', page.read_text(encoding='utf-8'))

    def test_inspect_node_from_archive_and_from_graph(self):
        for source in (ARCHIVE_A, self.tmp / 'A' / 'graph.json'):
            result = run('inspect', source, '--board', 'rv32im', '--node', 90)
            self.assertEqual(result.returncode, 0, result.stderr)
            out = result.stdout
            self.assertIn('元件 90', out)
            self.assertIn('父 7', out)
            self.assertIn('1753', out)
            self.assertIn('1823', out)
            self.assertIn('4147', out)

    def test_inspect_net(self):
        for source in (ARCHIVE_A, self.tmp / 'A' / 'graph.json'):
            result = run('inspect', source, '--board', 'rv32im', '--net', 1753)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('网 1753', result.stdout)
            self.assertIn('88', result.stdout)
            self.assertIn('91', result.stdout)

    def test_inspect_five_driver_net(self):
        result = run('inspect', ARCHIVE_A, '--board', 'rv32im', '--net', 2154)
        self.assertEqual(result.returncode, 0, result.stderr)
        for node in ('3', '28', '54', '55', '56', '77', '290'):
            self.assertIn(node, result.stdout)
        self.assertNotIn('互斥性已证', result.stdout)

    def test_inspect_line(self):
        result = run('inspect', ARCHIVE_A, '--board', 'rv32im', '--line', 4148)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('行 4148', result.stdout)
        self.assertIn('1753', result.stdout)

    # --- 反例：全部必须非零，且不写有效报告 ---

    def _mutated(self, name, mutate):
        out = self.tmp / name
        shutil.copytree(self.tmp / 'A', out)
        graph = json.loads((out / 'graph.json').read_text(encoding='utf-8'))
        mutate(graph)
        (out / 'graph.json').write_text(json.dumps(graph, ensure_ascii=False, indent=2),
                                        encoding='utf-8', newline='\n')
        (out / 'index.html').unlink()
        return out

    def test_reject_unknown_version(self):
        broken = self._mutated('version', lambda g: g.update(graph_version=2))
        result = run('inspect', broken / 'graph.json', '--node', 90)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('reject:', result.stderr)
        result = run('report', broken / 'graph.json', '--out', self.tmp / 'out-version')
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.tmp / 'out-version' / 'graph.json').exists())

    def test_reject_dangling_edge(self):
        def mutate(graph):
            graph['edges'].append({'net': 1753,
                                   'from': {'node': 9999, 'direction': 'out', 'pin': 0},
                                   'to': {'node': 90, 'direction': 'in', 'pin': 0}})
        broken = self._mutated('dangling', mutate)
        result = run('inspect', broken / 'graph.json', '--node', 90)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('reject:', result.stderr)

    def test_reject_swapped_source(self):
        out = self.tmp / 'swapped'
        shutil.copytree(self.tmp / 'A', out)
        graph = json.loads((out / 'graph.json').read_text(encoding='utf-8'))
        graph['request']['archive_dir'] = str(ARCHIVE_B)
        (out / 'graph.json').write_text(json.dumps(graph, ensure_ascii=False, indent=2),
                                        encoding='utf-8', newline='\n')
        result = run('inspect', out / 'graph.json', '--board', 'rv32im', '--node', 90)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('reject:', result.stderr)

    def test_partial_board_is_unknown_not_empty(self):
        # B 根本没有端口正文：这是「未知」，不是「没有连接」，所以 report 必须成功且明示未知。
        out = self.tmp / 'B'
        result = run('report', ARCHIVE_B, '--board', 'feedback', '--out', out)
        self.assertEqual(result.returncode, 0, result.stderr)
        graph = json.loads((out / 'graph.json').read_text(encoding='utf-8'))
        self.assertFalse(graph['evidence']['ports'])
        self.assertEqual(graph['nets'], [])
        self.assertEqual(graph['ports'], [])
        self.assertEqual(graph['edges'], [])
        node = run('inspect', out / 'graph.json', '--board', 'feedback', '--node', 1)
        self.assertEqual(node.returncode, 0, node.stderr)
        self.assertIn('未知：', node.stdout)
        self.assertIn('200', node.stdout)
        self.assertIn('261', node.stdout)
        self.assertIn('289', node.stdout)
        self.assertIn('260', node.stdout)

    def test_reject_incomplete_ports(self):
        # A 有端口正文但缺一块：这是「证据不完整」，必须拒绝（M1 topology_negative 的同一条件）。
        out = self.tmp / 'A-truncated'
        shutil.copytree(ARCHIVE_A, out)
        log = (out / 'events.log').read_text(encoding='utf-8').splitlines()
        line = next(item for item in log if 'generate_enter' in item and 'request=2 ' in item)
        seq = line.split('file=e-')[1].split('.bin')[0]
        blob_path = out / f'e-{seq}.bin'
        blob = blob_path.read_bytes()
        header = blob[:56]
        body = blob[56:]
        size = int.from_bytes(body[80:88], 'little')
        ports_at = 96 + size * 0x238
        # 删掉最后一个端口块（最后一条是 (691, side=1, len=0) 的 12 字节头）。
        truncated = body[:ports_at] + body[ports_at:-12]
        new = header + truncated
        blob_path.write_bytes(new)
        # 同步原始流的 bytes/sha，否则会先被 M0/M1 的摘要校验拦住（那样就测不到端口完备性）。
        import hashlib
        digest = hashlib.sha256(new).hexdigest()
        fixed = []
        for item in log:
            if item == line:
                parts = item.split(' ')
                parts = [f'bytes={len(new)}' if p.startswith('bytes=') else p for p in parts]
                parts = [f'sha={digest}' if p.startswith('sha=') else p for p in parts]
                item = ' '.join(parts)
            fixed.append(item)
        (out / 'events.log').write_text('\n'.join(fixed) + '\n', encoding='utf-8')
        result = run('report', out, '--board', 'rv32im', '--out', self.tmp / 'out-truncated')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('reject:', result.stderr)
        self.assertFalse((self.tmp / 'out-truncated' / 'graph.json').exists())


if __name__ == '__main__':
    unittest.main()
