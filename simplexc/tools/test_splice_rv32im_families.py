"""Rejections for the reviewed whole-board splice provenance checks."""

from types import SimpleNamespace
import unittest

from splice_rv32im_families import Projection, parse_projection, render_projection
from services.si_archive import RunPort
from services.si_port_bindings import ConnectedInput, SourceAction, ValueDriver


class ProjectionOriginsTest(unittest.TestCase):
    def test_reports_intermediate_and_output_definition_owners(self):
        emission = b'RESULT 42 0 1\nlet runv0 = U8 (runin5)\nlet runv1 = U8 (runv0)\n'
        projection = parse_projection(emission, b'0 42\n1 42\n')
        self.assertEqual(tuple(projection.definitions[42]), (0, 1))
        with self.assertRaisesRegex(ValueError, 'cover every definition'):
            parse_projection(emission, b'1 42\n')

    def test_result_cannot_publish_another_records_value(self):
        emission = b'RESULT 42 0 0\nRESULT 43 0 1\nlet runv0 = U8 (1)\nlet runv1 = U8 (2)\n'
        with self.assertRaisesRegex(ValueError, 'does not belong to its producer'):
            parse_projection(emission, b'0 43\n1 42\n')


class ProjectionInputVersionsTest(unittest.TestCase):
    def setUp(self):
        self.producer = RunPort(0, 'out', 0, 2189, 32)
        self.consumer = RunPort(1, 'in', 0, 2189, 32)
        self.result = RunPort(1, 'out', 0, 42, 32)
        self.version = SourceAction(0, 23)
        self.chunks = {0: [b'// 0', b'var vid2189 = U32 (1)'],
                       1: [b'// 1', b'var vid42 = U32 (vid2189)']}
        self.projection = Projection({0: {0: 'U32 (1)'}, 1: {1: 'U32 (runv0)'}},
                                     {0: {0: 0}, 1: {0: 1}})

    def render(self, input_port, version):
        nets = {
            2189: SimpleNamespace(settlement=None, drivers=(
                ValueDriver(self.producer, self.version, ()),)),
            42: SimpleNamespace(settlement=None, drivers=(
                ValueDriver(self.result, SourceAction(1, 50), ()),)),
        }
        archive = SimpleNamespace(ports=(self.producer, input_port, self.result),
                                  records=(bytes([1]), bytes([2])))
        bindings = SimpleNamespace(identity=None, net=lambda net, **_: nets[net],
                                   input=lambda port, **_: ConnectedInput(
                                       port, nets[port.net], None, version))
        return render_projection('test', self.projection, self.chunks, archive, bindings)

    def test_use_producer_net_only_at_bound_reader_version(self):
        rendered, reads = self.render(self.consumer, self.version)
        self.assertIn('let testv1 = U32 (vid2189)', rendered[1][0])
        self.assertEqual(reads, {(0, 2189, 1, 23)})
        with self.assertRaisesRegex(ValueError, 'wrong input version of net 2189'):
            self.render(self.consumer, SourceAction(0, 24))

    def test_reject_output_value_without_original_input_binding(self):
        with self.assertRaisesRegex(ValueError, 'unbound cross-region read of net 2189'):
            self.render(RunPort(1, 'in', 0, 99, 32), self.version)


if __name__ == '__main__':
    unittest.main()
