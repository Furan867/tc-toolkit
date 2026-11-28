"""两档现场归档 → graph.json 的数字断言，以及 v1 的七类拒绝。

只读原工作树的既有证据（可用 `TC_TOOLKIT_ROOT` 改指向副本）；不启游戏、不写原档。
"""

import copy
import json
import os
import struct
import unittest
from pathlib import Path

from services import si_archive
from services.circuit_graph import (GraphRejected, describe_line, describe_net, describe_node,
                                    parse_archive, validate_graph)

ROOT = Path(__file__).resolve().parents[1]
_TC = Path(os.environ.get('TC_TOOLKIT_ROOT', 'D:/home/code-proj/Agent/proj/tc/tc-toolkit'))
ARCHIVE_A = Path(os.environ.get('CIRCUIT_GRAPH_ARCHIVE_A',
                                _TC / 'tmp/si-feedback/rv32im-v6-02/request'))
ARCHIVE_B = Path(os.environ.get('CIRCUIT_GRAPH_ARCHIVE_B',
                                _TC / 'tmp/si-feedback/v4-01/request-fixed'))


def _graph(root, board):
    return parse_archive(root, board)


class ArchiveTest(unittest.TestCase):
    """M1 的校验器搬进 services 后，必须与 tmp/ 里的原实现逐字一致。"""

    @classmethod
    def setUpClass(cls):
        for archive in (ARCHIVE_A, ARCHIVE_B):
            if not archive.is_dir():
                raise unittest.SkipTest(f'缺现场归档：{archive}')

    def test_archive_a_matches_original(self):
        index = si_archive.check(ARCHIVE_A, 'rv32im', True)
        self.assertEqual(index['request_index'], 2)
        self.assertEqual(index['ports'], {'entries': 1384, 'complete': 1384,
                                          'partial': 0, 'records': 692})

    def test_archive_b_has_no_ports(self):
        index = si_archive.check(ARCHIVE_B, 'feedback', False)
        self.assertEqual(index['request_index'], 2)
        with self.assertRaises(si_archive.Rejected) as caught:
            si_archive.check(ARCHIVE_B, 'feedback', True)
        self.assertIn('缺端口正文', str(caught.exception))

    def test_wrong_board_is_rejected(self):
        with self.assertRaises(si_archive.Rejected) as caught:
            si_archive.check(ARCHIVE_A, 'feedback', True)
        self.assertIn('目标板请求不唯一', str(caught.exception))


class GraphATest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not ARCHIVE_A.is_dir():
            raise unittest.SkipTest(f'缺现场归档：{ARCHIVE_A}')
        cls.graph = _graph(ARCHIVE_A, 'rv32im')

    def node(self, index):
        return next(item for item in self.graph['nodes'] if item['index'] == index)

    def net(self, net_id):
        return next(item for item in self.graph['nets'] if item['id'] == net_id)

    def component(self, index, mode):
        return next(item for item in self.graph['source_lines']['components']
                    if item['node'] == index and item['mode'] == mode)

    def test_shape(self):
        self.assertEqual(self.graph['graph_version'], 1)
        self.assertEqual(len(self.graph['nodes']), 692)
        self.assertEqual(len(self.graph['nets']), 619)
        self.assertEqual(len(self.graph['ports']), 1913)
        self.assertEqual(len(self.graph['edges']), 9592)
        self.assertEqual(self.graph['evidence'],
                         {'hierarchy': True, 'ports': True, 'source_lines': True})
        self.assertEqual(self.graph['source_lines']['modes'],
                         {'refresh': {'start_line': 237, 'end_line': 6395},
                          'run': {'start_line': 6397, 'end_line': 10429}})
        self.assertEqual(self.graph['request']['si_lines'], 10515)
        self.assertEqual(self.graph['request']['board'], 'rv32im')

    def test_node_90_identity_and_parent(self):
        node = self.node(90)
        self.assertEqual(node['kind'], 101)
        self.assertEqual(node['kind_name'], 'com_static_indexer')
        self.assertEqual(node['permanent_id'], '4053713532245795918')
        self.assertEqual(node['parent'], 7)
        self.assertEqual(node['parent_permanent_id'], '3066499806548770345')
        self.assertEqual((node['input_pins'], node['output_pins']), (1, 1))

    def test_node_90_ports(self):
        ports = {(p['direction'], p['pin']): p for p in self.graph['ports'] if p['node'] == 90}
        self.assertEqual(ports[('in', 0)]['net'], 1753)
        self.assertEqual(ports[('in', 0)]['bits'], 4)
        self.assertEqual(ports[('out', 0)]['net'], 1823)
        self.assertEqual(ports[('out', 0)]['bits'], 1)

    def test_net_1753(self):
        net = self.net(1753)
        self.assertEqual(net['drivers'], [[88, 0]])
        self.assertIn([90, 0], net['readers'])
        self.assertIn([91, 0], net['readers'])
        self.assertEqual(len(net['readers']), 32)

    def test_net_1823(self):
        net = self.net(1823)
        self.assertEqual(net['drivers'], [[90, 0]])
        self.assertEqual(net['readers'], [[92, 0]])

    def test_net_2154_five_drivers(self):
        net = self.net(2154)
        self.assertEqual(net['drivers'], [[3, 0], [28, 0], [54, 0], [55, 0], [56, 0]])
        self.assertIn([77, 4], net['readers'])
        self.assertIn([290, 0], net['readers'])
        # 互斥性未证：报告只能说「未证」，不能声称任一驱动可省。
        text = describe_net(self.graph, 2154)
        self.assertIn('互斥性未证', text)
        self.assertNotIn('可省任一', text)

    def test_driver_count_is_not_driver_count(self):
        # 网 2154 的五个驱动端口项都记 +0x40=5，但网 1144 记 1 却有 2 个驱动 —— 该字段语义未证。
        marks = {p['driver_count'] for p in self.graph['ports'] if p['net'] == 2154}
        self.assertEqual(marks, {1, 5})
        net_1144 = self.net(1144)
        self.assertEqual(len(net_1144['drivers']), 2)
        self.assertNotEqual({p['driver_count'] for p in self.graph['ports'] if p['net'] == 1144},
                            {2})

    def test_component_90_refresh(self):
        entry = self.component(90, 'refresh')
        self.assertEqual((entry['comment_line'], entry['body_start'], entry['body_end']),
                         (4147, 4148, 4150))
        self.assertEqual([(r['line'], r['nets']) for r in entry['reads']], [(4148, [1753])])
        self.assertEqual([(r['line'], r['nets']) for r in entry['writes']],
                         [(4149, [1823]), (4150, [1824])])
        self.assertEqual([(r['line'], r['net'], r['direction'], r['pins'])
                          for r in entry['port_lines']],
                         [(4148, 1753, 'in', [0]), (4149, 1823, 'out', [0])])
        self.assertEqual([(r['line'], r['op'], r['nets']) for r in entry['unbound']],
                         [(4150, 'write', [1824])])

    def test_component_90_run(self):
        entry = self.component(90, 'run')
        self.assertEqual((entry['comment_line'], entry['body_start'], entry['body_end']),
                         (9029, 9030, 9030))
        # run 段同一行同时写 1823、读 1753；只记成写会让运行段少一半。
        self.assertEqual([(r['line'], r['nets']) for r in entry['reads']], [(9030, [1753])])
        self.assertEqual([(r['line'], r['nets']) for r in entry['writes']], [(9030, [1823])])
        self.assertEqual(entry['unbound'], [])

    def test_source_text_is_verbatim(self):
        entry = self.component(90, 'refresh')
        self.assertEqual(
            entry['reads'][0]['text'],
            '    let value_id1823 = (U1 (load(<U32>, #SIMULATION_STATE + 1753)) << 0)')
        self.assertEqual(entry['comment_text'],
                         '    // 90 com_static_indexer 1 4053713532245795918 ')

    def test_components_without_comments_are_unknown(self):
        node = self.node(1)
        self.assertIsNone(node['kind_name'])
        self.assertFalse(any(entry['node'] == 1
                             for entry in self.graph['source_lines']['components']))

    def test_describe_node_line_net(self):
        self.assertIn('元件 90', describe_node(self.graph, 90))
        self.assertIn('父 7', describe_node(self.graph, 90))
        self.assertIn('4147', describe_node(self.graph, 90))
        self.assertIn('网 1753', describe_line(self.graph, 4148))
        self.assertIn('网 2154', describe_net(self.graph, 2154))
        self.assertIn('未知：', describe_line(self.graph, 10))


class GraphBTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not ARCHIVE_B.is_dir():
            raise unittest.SkipTest(f'缺现场归档：{ARCHIVE_B}')
        cls.graph = _graph(ARCHIVE_B, 'feedback')

    def component(self, index, mode):
        return next(item for item in self.graph['source_lines']['components']
                    if item['node'] == index and item['mode'] == mode)

    def test_shape_and_unknown_ports(self):
        self.assertEqual(len(self.graph['nodes']), 4)
        self.assertEqual(self.graph['evidence'],
                         {'hierarchy': True, 'ports': False, 'source_lines': True})
        for key in ('nets', 'ports', 'edges'):
            self.assertEqual(self.graph[key], [])

    def test_node_1_slots(self):
        node = next(item for item in self.graph['nodes'] if item['index'] == 1)
        self.assertEqual(node['kind_name'], 'com_delay_line_bit')
        self.assertEqual(node['permanent_id'], '91001')
        self.assertIsNone(node['parent'])
        refresh = self.component(1, 'refresh')
        self.assertEqual([(r['line'], r['nets']) for r in refresh['reads']], [(201, [261])])
        self.assertEqual([(r['line'], r['nets']) for r in refresh['writes']],
                         [(202, [256]), (203, [257])])
        run = self.component(1, 'run')
        self.assertEqual([(r['line'], r['nets']) for r in run['reads']], [(290, [260])])
        self.assertEqual([(r['line'], r['nets']) for r in run['writes']],
                         [(291, [261]), (292, [256])])

    def test_no_port_lines_without_evidence(self):
        for entry in self.graph['source_lines']['components']:
            self.assertEqual(entry['port_lines'], [])
            self.assertEqual(entry['unbound'], [])

    def test_describe_says_unknown(self):
        text = describe_node(self.graph, 1)
        self.assertIn('未知：', text)
        self.assertIn('261', text)
        self.assertIn('200', text)
        self.assertIn('289', text)


class RejectTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not (ARCHIVE_A.is_dir() and ARCHIVE_B.is_dir()):
            raise unittest.SkipTest('缺现场归档')
        cls.graph = _graph(ARCHIVE_A, 'rv32im')

    def mutate(self):
        return copy.deepcopy(self.graph)

    def assert_rejected(self, graph, fragment):
        with self.assertRaises(GraphRejected) as caught:
            validate_graph(graph)
        self.assertIn(fragment, str(caught.exception))

    def test_unknown_version(self):
        graph = self.mutate()
        graph['graph_version'] = 2
        self.assert_rejected(graph, '图版本')

    def test_dangling_edge(self):
        graph = self.mutate()
        graph['edges'].append({'net': 1753,
                               'from': {'node': 9999, 'direction': 'out', 'pin': 0},
                               'to': {'node': 90, 'direction': 'in', 'pin': 0}})
        self.assert_rejected(graph, '边与网不自洽')

    def test_dangling_parent(self):
        graph = self.mutate()
        graph['nodes'][90]['parent'] = 4321
        self.assert_rejected(graph, '父')

    def test_port_line_not_in_ports(self):
        graph = self.mutate()
        entry = next(item for item in graph['source_lines']['components']
                     if item['node'] == 90 and item['mode'] == 'refresh')
        entry['port_lines'].append({'line': 4148, 'net': 1753, 'direction': 'out', 'pins': [0]})
        self.assert_rejected(graph, '该方向没有这个端口')

    def test_ports_flag_off_but_ports_present(self):
        graph = self.mutate()
        graph['evidence']['ports'] = False
        self.assert_rejected(graph, '非空')

    def test_net_without_matching_edges(self):
        graph = self.mutate()
        graph['edges'] = [edge for edge in graph['edges'] if edge['net'] != 1823]
        self.assert_rejected(graph, '边与网不自洽')

    def test_text_must_match_source(self):
        graph = self.mutate()
        entry = next(item for item in graph['source_lines']['components']
                     if item['node'] == 90 and item['mode'] == 'refresh')
        entry['reads'][0]['text'] = '    let value_id1823 = 改过的行'
        with self.assertRaises(GraphRejected) as caught:
            validate_graph(graph, (ARCHIVE_A / 'request.si').read_bytes())
        self.assertIn('原文不符', str(caught.exception))

    def test_text_matches_when_honest(self):
        validate_graph(self.graph, (ARCHIVE_A / 'request.si').read_bytes())


if __name__ == '__main__':
    unittest.main()
