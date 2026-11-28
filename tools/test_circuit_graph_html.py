"""单文件 HTML 渲染的离线约束与数据回读。"""

import json
import re
import unittest

from services.circuit_graph_html import render_html


def _graph(ports=True, evil=False):
    nodes = [
        dict(index=7, kind=78, kind_name='com_custom', permanent_id='3066499806548770345',
             parent=None, parent_permanent_id=None, input_pins=1, output_pins=0),
        dict(index=88, kind=80, kind_name='com_cc_input_buffer', permanent_id='11',
             parent=7, parent_permanent_id='3066499806548770345', input_pins=0, output_pins=1),
        dict(index=90, kind=101, kind_name='com_static_indexer', permanent_id='4053713532245795918',
             parent=7, parent_permanent_id='3066499806548770345', input_pins=1, output_pins=1),
        dict(index=92, kind=84, kind_name='com_probe_wire_bit', permanent_id='12',
             parent=7, parent_permanent_id='3066499806548770345', input_pins=1, output_pins=0),
        dict(index=91, kind=101, kind_name='com_static_indexer', permanent_id='13',
             parent=7, parent_permanent_id='3066499806548770345', input_pins=1, output_pins=1),
    ]
    port_items = [
        dict(node=88, direction='out', pin=0, net=1753, bits=4, driver_count=1, state=0),
        dict(node=90, direction='in', pin=0, net=1753, bits=4, driver_count=1, state=0),
        dict(node=91, direction='in', pin=0, net=1753, bits=4, driver_count=1, state=0),
        dict(node=90, direction='out', pin=0, net=1823, bits=1, driver_count=1, state=0),
        dict(node=92, direction='in', pin=0, net=1823, bits=1, driver_count=1, state=0),
    ]
    nets = [
        dict(id=1753, bits=4, drivers=[[88, 0]], readers=[[90, 0], [91, 0]]),
        dict(id=1823, bits=1, drivers=[[90, 0]], readers=[[92, 0]]),
        dict(id=2154, bits=4, drivers=[[88, 0], [90, 0]], readers=[[92, 0]]),
    ]
    text = '// 90 com_static_indexer 1 4053713532245795918 </script><img src=x>' if evil else ''
    components = [dict(node=90, mode='refresh', comment_line=4147, body_start=4148, body_end=4150,
                       comment_text=text or '    // 90 com_static_indexer 1 4053713532245795918 ',
                       reads=[dict(line=4148, nets=[1753], text='    let value_id1823 = ...')],
                       writes=[dict(line=4149, nets=[1823], text='    store(#SIMULATION_STATE + 1823, ...)')],
                       port_lines=[dict(line=4148, net=1753, direction='in', pins=[0]),
                                   dict(line=4149, net=1823, direction='out', pins=[0])],
                       unbound=[dict(line=4150, op='store', nets=[1824], text='    store(...)')]),
                  dict(node=91, mode='refresh', comment_line=4136, body_start=4137, body_end=4138,
                       comment_text='    // 91 com_static_indexer 1 5810755498332154324 ',
                       reads=[dict(line=4137, nets=[1753], text='    let value_id1821 = ...')],
                       writes=[dict(line=4138, nets=[1821], text='    store(...)')],
                       port_lines=[dict(line=4137, net=1753, direction='in', pins=[0])],
                       unbound=[dict(line=4138, op='store', nets=[1821], text='    store(...)')]),
                  dict(node=90, mode='run', comment_line=9029, body_start=9030, body_end=9030,
                       comment_text='            // 90 com_static_indexer 1 4053713532245795918 ',
                       reads=[dict(line=9030, nets=[1753], text='            var vid1823 = ...')],
                       writes=[dict(line=9030, nets=[1823], text='            var vid1823 = ...')],
                       port_lines=[dict(line=9030, net=1753, direction='in', pins=[0]),
                                   dict(line=9030, net=1823, direction='out', pins=[0])],
                       unbound=[])]
    return dict(
        graph_version=1,
        request=dict(archive_dir='D:/x', board='rv32im', session_id='s', pid=1, request_index=2,
                     events={}, si_sha256='a' * 64, si_bytes=1, si_lines=10515,
                     canonical_sha256='b' * 64),
        evidence=dict(hierarchy=True, ports=ports, source_lines=True),
        nodes=nodes,
        nets=nets if ports else [],
        ports=port_items if ports else [],
        edges=[] if not ports else
        [dict(net=1753, **{'from': dict(node=88, direction='out', pin=0)},
              to=dict(node=90, direction='in', pin=0))],
        source_lines=dict(modes=dict(refresh=dict(start_line=237, end_line=6395),
                                     run=dict(start_line=6397, end_line=10429)),
                          components=components),
    )


class RenderTest(unittest.TestCase):
    def test_single_file_without_network(self):
        html = render_html(_graph())
        self.assertTrue(html.lstrip().lower().startswith('<!doctype html>'))
        for pattern in ('<link', ' src=', 'import ', 'fetch(', 'XMLHttpRequest', 'http://', 'https://'):
            self.assertNotIn(pattern, html.replace('"https://', '"https://'))

    def test_payload_round_trips(self):
        html = render_html(_graph())
        blob = re.search(r'<script id="graph" type="application/json">(.*?)</script>', html, re.S)[1]
        self.assertEqual(json.loads(blob), _graph())

    def test_payload_cannot_close_script(self):
        html = render_html(_graph(evil=True))
        blob = re.search(r'<script id="graph" type="application/json">(.*?)</script>', html, re.S)[1]
        self.assertNotIn('</script', blob.lower())
        self.assertEqual(json.loads(blob), _graph(evil=True))

    def test_unknown_ports_are_explicit(self):
        html = render_html(_graph(ports=False))
        self.assertIn('没有端口正文', html)
        self.assertIn('不能当作没有连接', html)


if __name__ == '__main__':
    unittest.main()
