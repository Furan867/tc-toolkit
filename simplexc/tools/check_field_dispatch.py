#!python3
"""Check a cross-block field dispatch against an independent page oracle.

The fixture keeps the dispatch block reachable from two predecessors (a loop body
opening diamond), extracts the field there, and compares it against seven distinct
values that drive separate branch bodies.
"""

import argparse
from pathlib import Path
import random
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
M32 = 0xffffffff
SENTINEL = 0xca06b477728d0bdf
# One iteration per field value, so a single page covers the whole field.
ITERATIONS = 32
FIELD_MASK = 0x1f
LANE_MASK = 0x1f0000
LANE_HIT = 0x30000
CASE_FIELDS = (3, 7, 11, 16, 21, 26, 30)
FALLBACK_INDEX = len(CASE_FIELDS)
SLOT_BYTES = 8
ACC_SLOT = 2048
TOTAL_SLOT = 2056
PRELATE_SLOT = 2304
PRELATE_ACC_SLOT = 2320
PROBE_SLOT = 2560
CASE_SLOT = 3072
PRELATE_HIT = 0x1050000
PRELATE_MISS = 0x70000


def plus(left, right):
    return (left + right) & M32


def case_body(index, field):
    shift = 8 + index % 4
    yield "            acc = acc ^ lane"
    yield f"            let mixed_{index} = (value >> {shift}) + {field}"
    yield f"            acc = acc ^ mixed_{index}"
    yield "            acc = acc + ((value >> 16) & 0xff)"
    yield "            if (value & 0x3f) == 0x23 {"
    yield f"                acc = acc ^ (value >> {12 + index})"
    yield f"                store(#BASE + {PROBE_SLOT}, U64 acc)"
    yield "            } else {"
    yield f"                acc = acc + (value >> {3 + index % 3})"
    yield "            }"
    yield f"            if lane_bits == {LANE_HIT:#x} {{"
    yield "                acc = acc + (value & 0xff)"
    yield "            } else {"
    yield "                acc = acc ^ ((value >> 4) & 0x1f)"
    yield "            }"
    yield f"            store(#BASE + {CASE_SLOT + SLOT_BYTES * index}, U64 acc)"


def fallback_body():
    yield "            acc = acc ^ lane"
    yield "            acc = acc + 0x9e3779b9"
    yield "            acc = acc ^ (value >> 7)"
    yield "            if (value & 0x40) != 0 {"
    yield "                acc = acc + (value & 0xff)"
    yield "            }"
    yield f"            if lane_bits == {LANE_HIT:#x} {{"
    yield "                acc = acc ^ ((value >> 5) & 0x3f)"
    yield "            } else {"
    yield "                acc = acc + (value >> 11)"
    yield "            }"
    yield f"            store(#BASE + {CASE_SLOT + SLOT_BYTES * FALLBACK_INDEX}, U64 acc)"


def synthesis():
    yield "const #BASE = Ptr 0x18000000000"
    yield ""
    yield "run_sim: while true {"
    yield "    var acc = U32 2166136261"
    yield "    var total = U32 0"
    yield "    var i = 0"
    yield f"    while i < {ITERATIONS} {{"
    yield "        var lane = U32 0"
    yield "        if (i & 2) != 0 {"
    yield f"            lane = U32 {PRELATE_HIT:#x}"
    yield "            acc = acc ^ (U32 i)"
    yield f"            store(#BASE + {PRELATE_SLOT}, U64 lane)"
    yield f"            store(#BASE + {PRELATE_ACC_SLOT}, U64 acc)"
    yield "        } else {"
    yield f"            lane = U32 {PRELATE_MISS:#x}"
    yield f"            store(#BASE + {PRELATE_SLOT + SLOT_BYTES}, U64 lane)"
    yield "        }"
    yield "        let value = load(<U32>, #BASE + i * 4)"
    yield f"        let field = value & {FIELD_MASK:#x}"
    yield f"        let lane_bits = value & {LANE_MASK:#x}"
    for index, field in enumerate(CASE_FIELDS):
        yield f"        let hit_{index} = field == {field}"
    yield "        let hits = U32 " + " + U32 ".join(
        f"hit_{index}" for index in range(len(CASE_FIELDS)))
    yield "        total = total + hits"
    for index, field in enumerate(CASE_FIELDS):
        keyword = "if" if index == 0 else "} elif"
        yield f"        {keyword} hit_{index} {{"
        yield from case_body(index, field)
    yield "        }"
    yield "        else {"
    yield from fallback_body()
    yield "        }"
    yield "        total = (total ^ acc) + 1"
    yield "        i += 1"
    yield "    }"
    yield f"    store(#BASE + {ACC_SLOT}, U64 acc)"
    yield f"    store(#BASE + {TOTAL_SLOT}, U64 total)"
    yield "    break"
    yield "}"


def case_effect(state, value, index, lane):
    """Mirror one branch body: the oracle half of the fixture contract."""

    acc = state["acc"] ^ lane
    shift = 8 + index % 4
    acc = acc ^ plus(value >> shift, CASE_FIELDS[index])
    acc = plus(acc, (value >> 16) & 0xff)
    if (value & 0x3f) == 0x23:
        acc = acc ^ (value >> (12 + index))
        state["writes"][PROBE_SLOT] = acc
    else:
        acc = plus(acc, value >> (3 + index % 3))
    if (value & LANE_MASK) == LANE_HIT:
        acc = plus(acc, value & 0xff)
    else:
        acc = acc ^ ((value >> 4) & 0x1f)
    state["acc"] = acc
    state["writes"][CASE_SLOT + SLOT_BYTES * index] = acc


def fallback_effect(state, value, lane):
    acc = state["acc"] ^ lane
    acc = plus(acc, 0x9e3779b9)
    acc = acc ^ (value >> 7)
    if value & 0x40:
        acc = plus(acc, value & 0xff)
    if (value & LANE_MASK) == LANE_HIT:
        acc = acc ^ ((value >> 5) & 0x3f)
    else:
        acc = plus(acc, value >> 11)
    state["acc"] = acc
    state["writes"][CASE_SLOT + SLOT_BYTES * FALLBACK_INDEX] = acc


def execute(values):
    state = {"acc": 2166136261, "total": 0, "writes": {}}
    case_for_field = {field: index for index, field in enumerate(CASE_FIELDS)}
    for position, value in enumerate(values):
        if position & 2:
            lane = PRELATE_HIT
            state["acc"] ^= position
            state["writes"][PRELATE_SLOT] = lane
            state["writes"][PRELATE_ACC_SLOT] = state["acc"]
        else:
            lane = PRELATE_MISS
            state["writes"][PRELATE_SLOT + SLOT_BYTES] = lane
        field = value & FIELD_MASK
        index = case_for_field.get(field)
        if index is not None:
            state["total"] = (state["total"] + 1) & M32
            case_effect(state, value, index, lane)
        else:
            fallback_effect(state, value, lane)
        state["total"] = ((state["total"] ^ state["acc"]) + 1) & M32
    return state


def vector_batches(rng, random_count):
    yield tuple(range(ITERATIONS))
    yield tuple(value | LANE_HIT for value in range(ITERATIONS))
    yield tuple(value | 0x7f0000 | 0x20 for value in range(ITERATIONS))
    yield tuple((((value * 7 + 3) & 0x1f) | 0x1050000) for value in range(ITERATIONS))
    yield tuple(0x23 | (value << 8) for value in range(ITERATIONS))
    yield tuple(0xffffffff for _ in range(ITERATIONS))
    for _ in range(random_count):
        yield tuple(rng.getrandbits(32) for _ in range(ITERATIONS))


def page_bytes(values, state):
    page = bytearray(struct.pack("<512Q", *([SENTINEL] * 512)))
    for position, value in enumerate(values):
        struct.pack_into("<I", page, 4 * position, value)
    if state is not None:
        struct.pack_into("<Q", page, ACC_SLOT, state["acc"])
        struct.pack_into("<Q", page, TOTAL_SLOT, state["total"])
        for offset, value in state["writes"].items():
            struct.pack_into("<Q", page, offset, value)
    return bytes(page)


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


def dispatch_report(messages):
    line = next((text for text in messages.splitlines()
                 if text.startswith("[decoder-dispatch] ")), None)
    if line is None:
        raise ValueError("missing decoder-dispatch report")
    counters = dict(re.findall(r"([a-z-]+)=(\d+)", line))
    missing = {"cases", "duplicated-instructions"} - counters.keys()
    if missing:
        raise ValueError(f"dispatch report lacks {sorted(missing)}: {line}")
    return line, int(counters["cases"]), int(counters["duplicated-instructions"])


def check(args):
    if args.vectors < 1:
        raise ValueError("select at least one randomized operand vector")
    work, cli = args.work.resolve(), args.cli.resolve()
    work.mkdir(parents=True)
    generator = random.Random(args.seed)
    source = work / "fields.si"
    source.write_text("\n".join(synthesis()) + "\n", encoding="ascii")
    host = ROOT / "simplexc/tools/bit_lanes_host.cc"
    vectors = work / "vectors.bin"
    batches = tuple(vector_batches(generator, args.vectors))
    fields = {value & FIELD_MASK for batch in batches for value in batch}
    if len(fields) != 1 << FIELD_MASK.bit_count():
        raise ValueError(f"vectors miss field values: {sorted(fields)}")
    lanes = {value & LANE_MASK for batch in batches for value in batch}
    if len(lanes) < 2 or LANE_HIT not in lanes:
        raise ValueError(f"vectors miss second-field combinations: {sorted(lanes)}")
    vectors.write_bytes(b"".join(page_bytes(values, None) + page_bytes(values, execute(values))
                                 for values in batches))
    sizes = {}
    for arm in ("default", "field-dispatch"):
        options = ["--field-dispatch", "--verbose"] if arm == "field-dispatch" else []
        obj, exe = work / f"{arm}.obj", work / f"{arm}.exe"
        messages = run([cli, "--src", source, "--objs-dir", args.objs_dir.resolve(),
                        "--obj-out", obj, "--out", work / f"{arm}.bin", *options],
                       work / f"{arm}.compile.log")
        if arm == "field-dispatch":
            line, cases, duplicated = dispatch_report(messages)
            if cases != 32:
                raise ValueError(f"expected 32 specialized field values: {line}")
            # The fixture only earns its name while a frozen copy stays worth 100 IR instructions.
            if duplicated < 100 * cases:
                raise ValueError(f"dispatch region is too small: {line}")
            print(line)
        run(["g++", "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic",
             "-Werror", host, obj, "-o", exe], work / f"{arm}.link.log")
        sizes[arm] = text_size(obj)
        output = run([exe, vectors, "--paired-pages"], work / f"{arm}.run.log").strip()
        if output != f"PASS {len(batches)} whole-page comparisons":
            raise ValueError(f"{arm}: unexpected oracle result: {output}")
        print(f"{arm}: {output}, .text={sizes[arm]} bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path,
                        default=ROOT / "simplexc/build/simplexc_cli.exe")
    parser.add_argument("--objs-dir", type=Path,
                        default=ROOT / "simplexc/build/objs")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=731045)
    parser.add_argument("--vectors", type=int, default=256)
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
