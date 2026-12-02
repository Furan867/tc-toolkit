#!python3
"""Compile random bit-lane circuits and check machine code against an oracle."""

import argparse
from dataclasses import dataclass
from pathlib import Path
import random
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
HOST = ROOT / "simplexc/tools/bit_lanes_host.cc"
WIDTHS = (5, 9, 13, 17, 23, 29, 37, 43, 53, 61, 64)
WORD_MASK = (1 << 64) - 1
SENTINEL = 0xca06b477728d0bdf


@dataclass(frozen=True)
class Lane:
    sources: tuple[tuple[int, int], ...]
    gates: tuple[str, ...]

    def expected(self, inputs):
        bits = [(inputs[src] >> bit) & 1 for src, bit in self.sources]
        result = bits[0]
        for gate, bit in zip(self.gates, bits[1:]):
            if gate == "&":
                result &= bit
            elif gate == "|":
                result |= bit
            else:
                result ^= bit
        return result


def circuits(rng, widths):
    for width in widths:
        split = rng.randrange(2, width - 1)
        rotate = rng.randrange(1, width)
        src = rng.sample(range(4), 3)
        gates = tuple(rng.choice("&|^") for _ in range(2))
        yield tuple(Lane(((src[0], (i + rotate) % width),), ())
                    for i in range(width))
        yield tuple(Lane(((src[i >= split], i),), ()) for i in range(width))
        yield tuple(Lane(tuple((s, i) for s in src), gates)
                    for i in range(width))
        offsets = tuple(rng.randrange(width) for _ in src)
        yield tuple(Lane(tuple((s, (i + shift) % width)
                               for s, shift in zip(src, offsets)), gates)
                    for i in range(width))
        yield tuple(Lane(((rng.randrange(4), rng.randrange(width)),), ())
                    for _ in range(width))


def synthesis(fixtures, rng):
    yield "const #BASE = Ptr 0x18000000000"
    yield "def run_lanes() None {"
    for source in range(4):
        yield f"    let input_{source} = load(<U64>, #BASE + {8 * source})"
    for case, lanes in enumerate(fixtures):
        width = len(lanes)
        packing_order = list(enumerate(lanes))
        rng.shuffle(packing_order)
        packed = []
        for pos, lane in packing_order:
            bits = []
            for idx, (src, bit) in enumerate(lane.sources):
                name = f"bit_{case}_{pos}_{idx}"
                yield f"    let {name} = U1 (input_{src} >> {bit}) & 1"
                bits.append(name)
            gate_expr = bits[0]
            for op, bit in zip(lane.gates, bits[1:]):
                gate_expr = f"({gate_expr} {op} {bit})"
            name = f"lane_{case}_{pos}"
            yield f"    let {name} = (U{width} {gate_expr}) << {pos}"
            packed.append(name)
        while len(packed) > 1:
            even = len(packed) - len(packed) % 2
            packed = [f"({a} | {b})" for a, b in zip(packed[:even:2],
                                                    packed[1:even:2])
                      ] + packed[even:]
        yield f"    let packed_{case} = {packed[0]}"
        yield f"    store(#BASE + {8 * (4 + case)}, U64 packed_{case})"
    yield "}"
    yield "run_sim: while true {"
    yield "    run_lanes()"
    yield "    break"
    yield "}"


def operands(rng, count):
    yield (0, 0, 0, 0)
    yield (WORD_MASK, WORD_MASK, WORD_MASK, WORD_MASK)
    yield (0x5555555555555555, 0xaaaaaaaaaaaaaaaa, WORD_MASK, 0)
    for bit in range(64):
        for src in range(4):
            yield tuple(1 << bit if i == src else 0 for i in range(4))
    for _ in range(count):
        yield tuple(rng.getrandbits(64) for _ in range(4))


def expected_pages(fixtures, inputs):
    for values in inputs:
        outputs = [
            sum(lane.expected(values) << i for i, lane in enumerate(lanes))
            for lanes in fixtures
        ]
        padding = [SENTINEL] * (512 - len(values) - len(outputs))
        yield struct.pack("<512Q", *values, *outputs, *padding)


def run(command, log):
    command = [str(part) for part in command]
    result = subprocess.run(command, cwd=ROOT, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, check=False, timeout=120)
    log.write_bytes(repr(command).encode() + b"\n" + result.stdout)
    if result.returncode:
        raise ValueError(f"{command[0]} exited {result.returncode}, see {log}")
    return result.stdout.decode("utf-8", errors="replace")


def text_size(obj):
    data = obj.read_bytes()
    header = struct.unpack_from("<HHIIIHH", data)
    start = 20 + header[5]
    total = 0
    for section in range(header[1]):
        offset = start + section * 40
        name, _, _, size = struct.unpack_from("<8sIII", data, offset)
        if name.rstrip(b"\0").startswith(b".text"):
            total += size
    if total == 0:
        raise ValueError(f"no machine code in {obj}")
    return total


def check(args):
    if (not 1 <= len(args.widths) <= 101
            or not all(4 <= width <= 64 for width in args.widths)):
        raise ValueError("select 1–101 widths in 4..64")
    if args.vectors < 1:
        raise ValueError("select at least one randomized operand vector")
    work, cli = args.work.resolve(), args.cli.resolve()
    work.mkdir()
    generator = random.Random(args.seed)
    fixtures = tuple(circuits(generator, args.widths))
    source = work / "lanes.si"
    text = "\n".join(synthesis(fixtures, generator)) + "\n"
    source.write_text(text, encoding="utf-8")
    vectors = work / "vectors.bin"
    expected = expected_pages(fixtures, operands(generator, args.vectors))
    vectors.write_bytes(b"".join(expected))
    sizes = []
    for arm in ("default", "enabled"):
        options = ["--recover-bit-lanes"] if arm == "enabled" else []
        obj, exe = work / f"{arm}.obj", work / f"{arm}.exe"
        compile_log = work / f"{arm}.compile.log"
        messages = run([cli, "--src", source, "--obj-out", obj,
                        "--out", work / f"{arm}.bin", *options], compile_log)
        pattern = r"roots=(\d+) removed=(\d+) inserted=(\d+)"
        decision = re.search(pattern, messages)
        if arm == "enabled":
            if not decision:
                raise ValueError(f"missing recovery report, see {compile_log}")
            roots, removed, inserted = map(int, decision.groups())
            if roots < 3 * len(args.widths) or removed <= inserted:
                raise ValueError(f"insufficient recovery, see {compile_log}")
            print(decision.group())
        elif decision:
            raise ValueError(f"default ran recovery, see {compile_log}")
        run(["g++", "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic",
             "-Werror", HOST, obj, "-o", exe], work / f"{arm}.link.log")
        sizes.append(text_size(obj))
        output = run([exe, vectors], work / f"{arm}.run.log").strip()
        print(f"{arm}: {output}, .text={sizes[-1]} bytes")
    if sizes[1] >= sizes[0]:
        raise ValueError("no emitted machine-code size reduction")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path,
                        default=ROOT / "simplexc/build/simplexc_cli.exe")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=318630241)
    parser.add_argument("--widths", type=int, nargs="+", default=WIDTHS)
    parser.add_argument("--vectors", type=int, default=2048)
    args = parser.parse_args()
    failures = (OSError, ValueError, subprocess.TimeoutExpired, struct.error)
    try:
        check(args)
    except failures as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
