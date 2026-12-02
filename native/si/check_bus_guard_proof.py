#!python3
"""Check same-request evidence for removing one bus's run settlement."""

import argparse
from collections import defaultdict
from dataclasses import dataclass, field
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys


COMPONENT = re.compile(r"^ {12}// (\d+) com_(\w+) -?\d+ (-?\d+)(?: |$)")
SWITCH_KIND = {12: "switch_bit", 25: "switch_word"}


class Rejected(ValueError):
    """The requested fold could not be proved."""


def require(condition, reason):
    if not condition:
        raise Rejected(reason)


@dataclass(frozen=True)
class Pin:
    slot: int
    net: int
    replay: int
    width: int
    drivers: int


@dataclass
class Record:
    kind: int
    permanent_id: int
    parent_id: int
    late: int
    inputs: list[Pin] = field(default_factory=list)
    outputs: list[Pin] = field(default_factory=list)


def read_graph(graph):
    header, *rows = graph.decode("ascii").splitlines()
    name, count = header.split("\t")
    require(name == "nodes", "missing graph header")
    records = {}
    current = None
    for row in rows:
        tag, *fields = row.split("\t")
        values = tuple(map(int, fields))
        if tag == "C":
            index, kind, permanent, parent, late, _ = values
            require(index not in records, "duplicate graph record")
            current = records[index] = Record(kind, permanent, parent, late)
        elif tag in ("I", "O") and current is not None:
            slot, _, net, _, replay, bits, drivers, _ = values
            pins = current.inputs if tag == "I" else current.outputs
            require(all(pin.slot != slot for pin in pins), "duplicate pin")
            pins.append(Pin(slot, net, replay, bits, drivers))
        else:
            require(current is not None and tag in ("K", "M"),
                    "unknown graph row")
    require(len(records) == int(count), "incomplete graph")
    return records


class RunSource:
    def __init__(self, source):
        self.lines = source.decode("utf-8").splitlines(keepends=True)
        starts = [i for i, line in enumerate(self.lines)
                  if line.startswith("def mode_run(")]
        require(len(starts) == 1, "mode_run source missing or ambiguous")
        start, = starts
        end = next((i for i in range(start + 1, len(self.lines))
                    if self.lines[i].rstrip() == "}"), None)
        require(end is not None, "unterminated mode_run source")
        self.headings = {}
        self.at_line = {}
        self.blocks = defaultdict(list)
        for i in range(start + 1, end):
            match = COMPONENT.match(self.lines[i])
            if match:
                record, kind, permanent = match.groups()
                record = int(record)
                require(record not in self.headings,
                        f"duplicate run record {record}")
                self.headings[record] = (kind, int(permanent))
            if i > start and self.headings:
                record = next(reversed(self.headings))
                self.at_line[i + 1] = record
                if not match:
                    self.blocks[record].append(self.lines[i].strip())

    def line(self, number):
        return self.lines[number - 1].strip()


def is_parent_mirror(record, pin):
    return record.kind == 78 and pin.replay == pin.net and pin.drivers == 1


def bind_run_ports(records, run, net, drive_lines, reader_lines, tail):
    by_driver = {}
    mirrors = set()
    for index, record in records.items():
        for pin in record.outputs:
            if pin.net != net or pin.width == 0:
                continue
            if is_parent_mirror(record, pin):
                heading = ("custom", record.permanent_id)
                require(run.headings.get(index) == heading,
                        f"unbound parent output {index}/{pin.slot}")
                mirrors.add(index)
                continue
            require(index not in by_driver,
                    f"multiple drive pins on record {index}")
            by_driver[index] = pin
    drive_ids = [run.at_line[line] for line in drive_lines]
    expected_ids = sorted(by_driver)
    require(sorted(drive_ids) == expected_ids,
            f"run and graph contributor sets differ: {drive_ids} vs "
            f"{expected_ids}")
    require(run.at_line[tail] == drive_ids[-1] or run.at_line[tail] in mirrors,
            "unbound settlement owner")
    replay_pins = set()
    widths = {pin.width for pin in by_driver.values()}
    require(len(widths) == 1, "contributor widths differ")
    bits, = widths
    require(run.line(drive_lines[0] - 2) == f"var vid{net} = U{bits} 0",
            "source bus initializer width does not match graph")
    for line, index in zip(drive_lines, drive_ids, strict=True):
        record = records[index]
        out = by_driver[index]
        heading = (SWITCH_KIND.get(record.kind), record.permanent_id)
        require(not record.late and len(record.outputs) == 1 and
                out.slot == 0 and out.drivers == len(drive_ids) and
                out.replay not in replay_pins and
                run.headings[index] == heading,
                f"unbound switch contributor {index}")
        pins = {pin.slot: pin for pin in record.inputs}
        require(pins.keys() == {0, 1} and pins[0].width == 1 and
                pins[1].width > 0 and
                all(p.drivers > 0 for p in pins.values()),
                f"unbound switch inputs {index}")
        data_line = (rf"vid{net} \|= U{out.width} +\(U{out.width} "
                     rf"\(\(U{pins[1].width} vid{pins[1].net}\)\)\)")
        require(run.line(line) == f"if (U1 vid{pins[0].net}) != 0 {{" and
                re.fullmatch(data_line, run.line(line + 1)),
                f"guard or data pin does not match SI for {index}")
        replay_pins.add(out.replay)

    read_ids = {run.at_line[line] for line in reader_lines}
    direct = set()
    carried = set()
    for index, record in records.items():
        for pin in record.inputs:
            if pin.net != net or pin.width == 0:
                continue
            if record.kind == 78 and pin.replay == net and pin.drivers == 1:
                heading = ("custom", record.permanent_id)
                matched_buffer = any(
                    records[reader].kind == 80 and
                    records[reader].parent_id == record.permanent_id
                    for reader in read_ids if reader in records
                )
                require(run.headings.get(index) == heading and matched_buffer,
                        f"unbound parent input {index}/{pin.slot}")
                carried.add(index)
            elif record.kind in (84, 85):
                kind = {84: "probe_wire_bit", 85: "probe_wire_word"}[record.kind]
                heading = (kind, record.permanent_id)
                require(run.headings.get(index) == heading and
                        not any(run.blocks[index]),
                        f"unbound probe reader {index}/{pin.slot}")
                carried.add(index)
            else:
                require(index not in direct and index in read_ids and
                        run.headings[index][1] == record.permanent_id and
                        pin.drivers == len(drive_ids) and pin.width in widths,
                        f"unbound direct reader {index}/{pin.slot}")
                direct.add(index)
    require(read_ids == direct,
            f"SI contains unbound bus readers: {sorted(read_ids - direct)}")
    return drive_ids, sorted(direct), sorted(carried), sorted(mirrors)


def exact_fold(run, net, drive_lines, tail):
    # Byte equality outside these edits preserves each effect's order.
    lines = run.lines.copy()
    first = drive_lines[0] - 1
    require(run.line(first) == f"var and_field_id{net} = ~vid{net}",
            "expected accumulator seed immediately before first drive")
    lines[first - 1] = ""
    for line in drive_lines:
        lines[line] = lines[line].replace(" |= ", " = ", 1)
        require(run.line(line + 2).startswith(f"and_field_id{net} &= ") and
                run.line(line + 3) == "}", "unrecognized drive source layout")
        lines[line + 1] = ""
    require([run.line(tail + i) for i in range(4)] == [
        f"if vid{net} > and_field_id{net} {{", "halt()", "}",
        f"let zid{net} = vid{net} >= and_field_id{net}",
    ], "unrecognized settlement source layout")
    lines[tail - 1:tail + 3] = [""] * 4
    return "".join(lines).encode("utf-8")


def check_bus(args, records, run, net, snapshot):
    bound_source = args.work / "bound.si"
    command = [str(args.proof.resolve()), str(bound_source.resolve()),
               str(net), snapshot]
    result = subprocess.run(command, capture_output=True, encoding="utf-8",
                            timeout=10, check=False)
    audit, start, smt = result.stdout.partition("(set-logic ")
    (args.work / f"{net}.audit.txt").write_text(audit, encoding="utf-8")
    require(not result.stderr and result.returncode in (0, 1),
            f"HIR proof failed: {result.stderr.strip()}")
    if result.returncode:
        reason = audit.strip().splitlines()[-1] if audit.strip() else ""
        require(reason.startswith("REJECT "), "missing HIR rejection reason")
        reason = reason.removeprefix("REJECT ")
    else:
        require(start, "missing solver query")
        reason = None
    bindings = defaultdict(list)
    for line in audit.splitlines():
        label, *fields = line.split()
        if label in {"DRIVER", "READER", "TAIL"}:
            bindings[label].append(int(fields[0]))
    if len(bindings["TAIL"]) != 1:
        raise Rejected(reason or "missing settlement audit")
    tail, = bindings["TAIL"]
    drivers = bindings["DRIVER"]
    drive_ids, direct, carried, mirrors = bind_run_ports(
        records, run, net, drivers, bindings["READER"], tail,
    )
    print(f"BIND {net} contributors={drive_ids} readers={direct} "
          f"hierarchy_or_probe={carried} parent_outputs={mirrors} "
          f"tail={run.at_line[tail]}")
    if reason:
        raise Rejected(reason)
    query = start + smt
    (args.work / f"{net}.smt2").write_text(query, encoding="ascii")
    answer = subprocess.run(
        [str(args.z3.resolve()), "-in", "-smt2"], input=query,
        capture_output=True, encoding="ascii", timeout=10, check=False,
    )
    solver_log = args.work / f"{net}.solver.txt"
    solver_log.write_text(answer.stdout + answer.stderr, encoding="ascii")
    verdict = answer.stdout.strip()
    solver_ok = answer.returncode == 0 and not answer.stderr
    require(solver_ok and verdict == "unsat",
            f"overlap query must be unsat, got {verdict!r}")
    expected = exact_fold(run, net, drivers, tail)
    if args.candidate is not None:
        require(args.candidate.read_bytes() == expected,
                "candidate changes bytes outside the certified fold")
    print(f"PASS {net} snapshot={snapshot} overlap={verdict} "
          f"folded_sha256={sha256(expected).hexdigest()}")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--proof", type=Path, required=True)
    cli.add_argument("--z3", type=Path, required=True)
    cli.add_argument("--source", type=Path, required=True)
    cli.add_argument("--graph", type=Path, required=True)
    cli.add_argument("--receipt", type=Path, required=True,
                     help="Trusted receipt binding the same request's inputs")
    cli.add_argument("--net", nargs=2, metavar=("NET", "SNAPSHOT_LOCAL"),
                     action="append", required=True)
    cli.add_argument("--work", type=Path, required=True,
                     help="New directory for the audit and solver query")
    cli.add_argument("--candidate", type=Path,
                     help="Check a proposed single-bus fold against the edit")
    args = cli.parse_args()
    try:
        require(args.candidate is None or len(args.net) == 1,
                "candidate requires exactly one net")
        source, graph = args.source.read_bytes(), args.graph.read_bytes()
        receipt = json.loads(args.receipt.read_text(encoding="utf-8"))
        require(isinstance(receipt, dict) and
                receipt.get("source_sha256") == sha256(source).hexdigest() and
                receipt.get("graph_sha256") == sha256(graph).hexdigest(),
                "graph/SI receipt mismatch")
        args.work.mkdir()
        (args.work / "bound.si").write_bytes(source)
        records, run = read_graph(graph), RunSource(source)
        passed = True
        for net, snapshot in args.net:
            try:
                check_bus(args, records, run, int(net), snapshot)
            except Rejected as error:
                print(f"REJECT {net} {error}")
                passed = False
        return 0 if passed else 1
    except (OSError, ValueError, KeyError,
            subprocess.SubprocessError) as error:
        print(f"REJECT {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
