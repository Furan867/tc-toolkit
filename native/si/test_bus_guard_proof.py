#!python3
"""Exercise the offline bus proof on alternate requests and unsafe folds."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


OPTIONS = None
CHECK = Path(__file__).with_name("check_bus_guard_proof.py")


def fixture(folded=False):
    seed = "" if folded else "            var and_field_id950 = ~vid950\n"
    tail = "" if folded else """            if vid950 > and_field_id950 {
                halt()
            }
            let zid950 = vid950 >= and_field_id950
"""

    def switch(guard, data):
        operator = "=" if folded else "|="
        payload = f"U8  (U8 ((U8 vid{data})))"
        acc = ("" if folded else
               f"                and_field_id950 &= {payload}\n")
        return (f"            if (U1 vid{guard}) != 0 {{\n"
                f"                vid950 {operator} {payload}\n{acc}"
                "            }\n")

    source = f"""var cache = U8 0
var commit_value = U8 0
var refresh_result = U8 0
var cycle = U64 0
var stop = false

def halt() None {{
    stop = true
}}

def mode_refresh() None {{
    refresh_result = cache
}}

def mode_run(selector: U8) None {{
    while !stop {{
            let sampled = U8 selector
            let vid951 = U1 (sampled == U8 1)
            let vid961 = U8 0x81
            let vid962 = U8 0x42
            // 1 com_switch_word 8 101
            cache = vid961
            var vid950 = U8 0
{seed}{switch(951, 961)}            // 2 com_switch_word 8 102
            let vid952 = U1 (sampled == U8 2)
{switch(952, 962)}{tail}            var or_other_bus = U8 0
            var and_other_bus = U8 255
            if selector == U8 3 {{
                or_other_bus |= vid961
                and_other_bus &= vid961
                or_other_bus |= vid962
                and_other_bus &= vid962
            }}
            if or_other_bus > and_other_bus {{
                halt()
            }}
            // 3 com_cc_input_buffer 8 103
            commit_value = vid950
            cycle += 1
            break
    }}
}}

run_sim: while true {{
    mode_run(U8 3)
    mode_refresh()
    break
}}
"""
    return source.encode("utf-8")


def graph_fixture():
    return b"""nodes\t3
C\t1\t25\t101\t0\t0\t0
I\t0\t1\t951\t1\t951\t1\t1\t0
I\t1\t1\t961\t1\t961\t8\t1\t0
O\t0\t1\t950\t1\t971\t8\t2\t0
C\t2\t25\t102\t0\t0\t0
I\t0\t1\t952\t1\t952\t1\t1\t0
I\t1\t1\t962\t1\t962\t8\t1\t0
O\t0\t1\t950\t1\t972\t8\t2\t0
C\t3\t80\t103\t0\t0\t0
I\t0\t1\t950\t1\t950\t8\t2\t0
"""


class BusGuardProofTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.attempt = 0

    def check(self, source=None, graph=None, candidate=None, receipt=None,
              nets=None):
        if source is None:
            source = fixture()
        if graph is None:
            graph = graph_fixture()
        if receipt is None:
            receipt = {
                "source_sha256": sha256(source).hexdigest(),
                "graph_sha256": sha256(graph).hexdigest(),
            }
        self.attempt += 1
        request = self.root / str(self.attempt)
        request.mkdir()
        (request / "source.si").write_bytes(source)
        (request / "graph.tsv").write_bytes(graph)
        receipt_path = request / "receipt.json"
        receipt_path.write_text(json.dumps(receipt), encoding="utf-8")
        self.work = request / "work"
        command = [
            sys.executable, "-B", str(CHECK), "--proof", str(OPTIONS.proof),
            "--z3", str(OPTIONS.z3), "--source", str(request / "source.si"),
            "--graph", str(request / "graph.tsv"),
            "--receipt", str(receipt_path),
            "--work", str(self.work),
        ]
        for net, snapshot in nets or ((950, "sampled"),):
            command.extend(("--net", str(net), snapshot))
        if candidate is not None:
            path = request / "candidate.si"
            path.write_bytes(candidate)
            command.extend(("--candidate", str(path)))
        result = subprocess.run(
            command, capture_output=True, encoding="utf-8", errors="replace",
            timeout=20, check=False,
        )
        return result.returncode, result.stdout + result.stderr

    def rejected(self, reason, **arguments):
        code, output = self.check(**arguments)
        self.assertEqual(code, 1, output)
        self.assertIn(reason, output)
        return output

    def test_exact_fold_accepts_new_board(self):
        code, output = self.check(candidate=fixture(folded=True))
        self.assertEqual(code, 0, output)
        self.assertIn("PASS 950 snapshot=sampled overlap=unsat", output)

    def test_mutable_snapshot_cannot_share_a_symbol(self):
        source = fixture().replace(b"let sampled", b"var sampled").replace(
            b"            let vid952",
            b"            sampled = U8 2\n            let vid952",
        )
        self.rejected("snapshot sampled has multiple reaching writes",
                      source=source)

    def test_intermediate_version_binds_at_actual_read(self):
        source = fixture().replace(
            b"            let vid951 = U1 (sampled == U8 1)",
            b"            var selector_copy = U8 sampled\n"
            b"            let vid951 = U1 (selector_copy == U8 1)",
        ).replace(
            b"            let vid952 = U1 (sampled == U8 2)",
            b"            selector_copy = U8 2\n"
            b"            let vid952 = U1 (selector_copy == U8 2)",
        )
        self.rejected("overlap query must be unsat, got 'sat'", source=source)

    def test_independent_sample_reads_cannot_share_a_symbol(self):
        source = fixture().replace(
            b"let vid952 = U1 (sampled == U8 2)",
            b"let sampled_again = U8 selector\n"
            b"            let vid952 = U1 (sampled_again == U8 2)",
        )
        self.rejected("unbound, shadowed or escaping local selector",
                      source=source)

    def test_by_reference_call_cannot_write_frozen_sample(self):
        source = fixture().replace(
            b"def mode_run(",
            b"def reset($value: U8) None {\n"
            b"    value = U8 2\n}\n\ndef mode_run(",
        ).replace(b"let sampled", b"var sampled").replace(
            b"            let vid952",
            b"            reset(sampled)\n            let vid952",
        )
        self.rejected("unbound, shadowed or escaping local sampled",
                      source=source)

    def test_extra_physical_driver_is_rejected(self):
        graph = graph_fixture().replace(b"nodes\t3", b"nodes\t4") + (
            b"C\t4\t25\t104\t0\t0\t0\nO\t0\t1\t950\t1\t973\t8\t3\t0\n"
        )
        self.rejected("run and graph contributor sets differ", graph=graph)

    def test_mismatched_guard_pin_is_rejected(self):
        graph = graph_fixture().replace(b"\t952\t", b"\t953\t")
        self.rejected("guard or data pin does not match SI for 2", graph=graph)

    def test_graph_reader_missing_from_si_is_rejected(self):
        graph = graph_fixture().replace(b"nodes\t3", b"nodes\t4") + (
            b"C\t4\t80\t104\t0\t0\t0\nI\t0\t1\t950\t1\t950\t8\t2\t0\n"
        )
        self.rejected("unbound direct reader 4/0", graph=graph)

    def test_si_reader_missing_from_graph_is_rejected(self):
        graph = graph_fixture().replace(
            b"I\t0\t1\t950\t1\t950\t8\t2\t0\n", b"",
        )
        self.rejected("SI contains unbound bus readers: [3]", graph=graph)

    def test_read_before_final_contribution_is_rejected(self):
        source = fixture().replace(
            b"            // 2 com_switch_word",
            b"            commit_value = vid950\n"
            b"            // 2 com_switch_word",
        )
        self.rejected("value read before final contribution", source=source)

    def test_live_high_z_is_rejected(self):
        source = fixture().replace(b"commit_value = vid950",
                                   b"commit_value = U8 zid950")
        self.rejected("live accumulator or validity", source=source)

    def test_cross_request_bytes_are_rejected(self):
        wrong = {"source_sha256": sha256(fixture()).hexdigest(),
                 "graph_sha256": sha256(graph_fixture() + b"\n").hexdigest()}
        self.rejected("graph/SI receipt mismatch", receipt=wrong)

    def test_disabled_driver_still_writes_refresh_cache(self):
        candidate = fixture(folded=True).replace(
            b"            cache = vid961\n", b"",
        ).replace(
            b"                vid950 =",
            b"                cache = vid961\n                vid950 =", 1,
        )
        self.rejected("candidate changes bytes outside the certified fold",
                      candidate=candidate)

    def test_other_bus_conflict_still_completes_commit_tick(self):
        candidate = fixture(folded=True).replace(
            b"                halt()", b"                return",
        )
        self.rejected("candidate changes bytes outside the certified fold",
                      candidate=candidate)

    def old_pair(self):
        if OPTIONS.toolkit is None:
            self.skipTest("pass --toolkit to verify the archived pair")
        tmp = OPTIONS.toolkit / "tmp"
        capture = tmp / "route-validation/live/fixture/capture.decoder-graph"
        receipt = tmp / "hwir-noncpu/replica-fold/decoder-graph.pair.json"
        return (
            (capture / "source_02.si").read_bytes(),
            (capture / "graph_02.tsv").read_bytes(),
            json.loads(receipt.read_text(encoding="utf-8")),
        )

    def test_archived_four_buses(self):
        source, graph, receipt = self.old_pair()
        selector_snapshots = ((1383, "vid1170"), (1726, "value_2"),
                              (2730, "value_2"), (2860, "vid1687"))
        code, output = self.check(source=source, graph=graph, receipt=receipt,
                                  nets=selector_snapshots)
        self.assertEqual(code, 0, output)
        for net, snapshot in selector_snapshots:
            verdict = f"PASS {net} snapshot={snapshot} overlap=unsat"
            self.assertIn(verdict, output)
        output = self.rejected("REJECT 1726 snapshot vid1153", source=source,
                               graph=graph, receipt=receipt,
                               nets=((1726, "vid1153"), (2730, "vid1153")))
        self.assertIn("REJECT 2730 snapshot vid1153", output)

    def test_archived_mutants_have_overlap(self):
        source, graph, _ = self.old_pair()
        run_at = source.index(b"def mode_run(")
        prefix, run = source[:run_at], source[run_at:]
        original_value = re.search(rb"var vid444 = ([^\r\n]+)", run, re.M)
        self.assertIsNotNone(original_value)
        value = original_value[1]
        cases = (
            (1383, "vid1170", b"var vid442 = ", value, 0x23),
            (2860, "vid1687", b"var vid1739 = ", b"U1 0", 0x6F),
        )
        for net, snapshot, declaration, replacement, word in cases:
            with self.subTest(net=net):
                mutant, count = re.subn(
                    rb"(" + declaration + rb")[^\r\n]+",
                    lambda match: match[1] + replacement, run,
                )
                self.assertEqual(count, 1)
                self.overlap_witness(prefix + mutant, graph, net,
                                     snapshot, word)

    def test_archived_old_and_new_bus_versions_can_overlap(self):
        source, graph, _ = self.old_pair()
        run_at = source.index(b"def mode_run(")
        prefix, run = source[:run_at], source[run_at:]
        anchor = b"            var vid1543 = U32 (U32 vid1153)"
        self.assertEqual(run.count(anchor), 1)
        update = b"            vid1153 = U32 3\n"
        mutant = prefix + run.replace(anchor, update + anchor)
        for net in (1726, 2730):
            with self.subTest(net=net):
                self.overlap_witness(mutant, graph, net, "value_2", 0x17)

    def overlap_witness(self, source, graph, net, snapshot, word):
        self.rejected("overlap query must be unsat, got 'sat'", source=source,
                      graph=graph, nets=((net, snapshot),))
        query = (self.work / f"{net}.smt2").read_text(encoding="ascii")
        sample = f"(assert (= sample (_ bv{word} 32)))"
        fixed = query.replace("(check-sat)", sample + "\n(check-sat)")
        result = subprocess.run(
            [str(OPTIONS.z3), "-in", "-smt2"], input=fixed, text=True,
            capture_output=True, timeout=10, check=True,
        )
        self.assertEqual(result.stdout.strip(), "sat")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--proof", type=Path, required=True)
    cli.add_argument("--z3", type=Path, required=True)
    cli.add_argument("--toolkit", type=Path)
    OPTIONS, test_args = cli.parse_known_args()
    unittest.main(argv=[sys.argv[0], *test_args])
