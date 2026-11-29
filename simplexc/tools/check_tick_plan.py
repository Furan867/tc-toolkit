#!python3
"""S1 验收壳：合并读者正例、单护卫必败负例、拒绝回退，全部走**实际机器码**。

复跑
----
    python simplexc/tools/check_tick_plan.py
    python simplexc/tools/check_tick_plan.py --only plan,paths      # 只跑这两组
    python simplexc/tools/check_tick_plan.py --json tmp/tick.json   # 机器可读摘要

本壳把「合法」与「确实少执行」分开举证：

| 组 | 判据 |
|---|---|
| `plan`     | 正例判成 `shared_guard`；单读者/缺定义守卫/读旧版状态/未知调用都被**拒绝**并给出原因 |
| `outputs`  | 合并守卫臂逐拍输出对上**独立参考**（`--reference`，先算再选）；单护卫臂必须对不上 |
| `paths`    | `div` 在**实际机器码**里的命中次数：合并守卫 `0/1/1/1`，附加无条件读者 `1/1/1/1` |
| `mutants`  | 只按第一个读者守卫的改写版必须被**独立对照**击穿（输出对不上真值，且计数不是 `0/1/1/1`）|
| `halt`     | 第 3 拍 `halt` 后仍提交该拍效果；停机拍与对照臂一致 |
| `fallback` | 拒绝时完整 `.si` 与「外壳 + 原稿片段」逐字节相同 |

计数为什么必须来自机器码：计划自己的摘要只说明我们打算怎么发射，不说明 O2 之后分支还在不在。
断点地址从**这份产物自己的字节**里取（`--debug-info` 的 `.si:` 行号映射），所以断的是实际执行
路径，不是文本形状。

退出码：0 = 全部通过；1 = 有失败；2 = 环境/构建问题。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SIMPLEXC = HERE.parent
ROOT = SIMPLEXC.parent
TESTDATA = SIMPLEXC / "tick_plan" / "testdata"
BUILD = SIMPLEXC / "build"
CLI = BUILD / "simplexc_cli.exe"
PLANNER = BUILD / "tick_plan.exe"
STDLIB = SIMPLEXC / "corpus" / "stdlib_prefix.si"
HOST_DIR = SIMPLEXC / "tools" / "host"
OBJS = BUILD / "objs"
DEFAULT_WORK = ROOT / "tmp" / "tick-plan-check"

# 逐拍输入 `(p, q)`：与 `testdata/shared_div.txt` 的 `input` 行同序。
PQ = [(0, 0), (0, 1), (1, 0), (1, 1)]
EXPECTED_XY = [[100, 200], [100, 13], [13, 200], [13, 13]]
EXPECTED_CALLS = [0, 1, 1, 1]
EXPECTED_CALLS_REPLAY = [1, 1, 1, 1]
HALT_TICK = 3

FAILURES: list[str] = []


def fail(what: str) -> None:
    FAILURES.append(what)
    print(f"FAIL  {what}")


def ok(what: str) -> None:
    print(f"PASS  {what}")


def run(cmd, cwd=None, timeout=900):
    env = os.environ.copy()
    env.setdefault("PYTHONIOENCODING", "utf-8")
    return subprocess.run([str(c) for c in cmd], cwd=str(cwd or ROOT), capture_output=True,
                          text=True, encoding="utf-8", errors="replace", timeout=timeout, env=env)


def tool(name: str) -> str:
    exe = shutil.which(name)
    if exe is None:
        print(f"FAIL  PATH 里没有 {name}", file=sys.stderr)
        raise SystemExit(2)
    return exe


def preflight() -> None:
    for exe, hint in ((CLI, "python simplexc/tools/build.py simplexc_cli"),
                      (PLANNER, "python simplexc/tools/build.py tick_plan")):
        if not exe.exists():
            print(f"FAIL  缺 {exe}（{hint}）", file=sys.stderr)
            raise SystemExit(2)
    for obj in ("entry_shim.o", "rt_min.o"):
        if not (OBJS / obj).exists():
            print(f"FAIL  缺 {OBJS / obj}（python simplexc/tools/build.py objs）", file=sys.stderr)
            raise SystemExit(2)


# ---------------------------------------------------------------- 夹具

def fixture_lines(path: Path) -> list[str]:
    return path.read_text(encoding="utf-8").splitlines()




def fixture_field(path: Path, name: str) -> list[str]:
    got = []
    for line in fixture_lines(path):
        t = line.split("#", 1)[0].split()
        if t and t[0] == name:
            got.append(line.strip())
    return got


def seeds(path: Path) -> list[list[int]]:
    """夹具的 `seed <槽位> <值>`：固定输入的初始内存值（宿主负责播种）。"""
    got = []
    for line in fixture_lines(path):
        t = line.split("#", 1)[0].split()
        if t[:1] == ["seed"]:
            got.append([int(t[1]), int(t[2])])
    return got


def state_slot(path: Path, name: str) -> int:
    for line in fixture_lines(path):
        t = line.split("#", 1)[0].split()
        if len(t) >= 5 and t[0] == "source" and t[1] == name and t[3] == "state":
            return int(t[4])
    raise SystemExit(f"夹具 {path} 里没有状态源 {name}")


def plan(fixture: Path, out_dir: Path, *extra: str) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    report = out_dir / "report.json"
    r = run([PLANNER, "--fixture", fixture, "--out-dir", out_dir, "--report", report, *extra])
    if r.returncode != 0:
        print(r.stdout, r.stderr, file=sys.stderr)
        raise SystemExit(f"规划器失败：{fixture}")
    return json.loads(report.read_text(encoding="utf-8"))["fixtures"][0]


def reference(fixture: Path) -> list[list[int]]:
    r = run([PLANNER, "--reference", "--fixture", fixture])
    if r.returncode != 0:
        print(r.stdout, r.stderr, file=sys.stderr)
        raise SystemExit("参考语义失败")
    rows = [json.loads(line) for line in r.stdout.splitlines() if line.startswith("{")]
    return [[row["y"], row["z"]] for row in rows]


# ---------------------------------------------------------------- 编译与计数

def compile_arm(src: Path, work: Path, name: str):
    work.mkdir(parents=True, exist_ok=True)
    blob, obj, layout = work / f"{name}.bin", work / f"{name}.obj", work / f"{name}.json"
    r = run([CLI, "--src", src, "--stdlib", STDLIB, "--out", blob, "--debug-info",
             "--obj-out", obj, "--offsets-out", layout])
    if r.returncode != 0:
        print(r.stdout, r.stderr, file=sys.stderr)
        raise SystemExit(f"编译失败：{src}")
    (work / f"{name}.asm").write_text(run([tool("objdump"), "-dl", obj]).stdout,
                                      encoding="utf-8", errors="replace")
    return blob, json.loads(layout.read_text(encoding="utf-8"))


def region_span(program: Path) -> tuple[int, int]:
    """已发射 `.si` 里**单拍区域**的行区间（含两端）。

    为什么按区域而不按单行取断点：`--debug-info` 把一条指令归到哪一行由 LLVM 决定（守卫块首行、
    赋值行、甚至合并后的行），把断点钉在我们自己算出来的单行上就会偶发「一行都没有」。
    区域边界是我们自己发射的骨架行，稳定可比。
    """
    lines = fixture_lines(program)
    start = next(i for i, line in enumerate(lines, 1) if "while cycle < burst_target_cycle" in line)
    end = next(i for i, line in enumerate(lines, 1)
               if i > start and "cycle += 1 // Do this late" in line)
    return start, end


HARNESS = '''\
import ctypes, json, re, sys, importlib.util
from pathlib import Path
def load(p, n):
    s = importlib.util.spec_from_file_location(n, p)
    m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m
sys.path.insert(0, r"{host_dir}")
support = load(r"{host_py}", "host")
src, blob, pq = sys.argv[1], sys.argv[2], json.loads(sys.argv[3])
y_slot, z_slot = int(sys.argv[4]), int(sys.argv[5])
region_lo, region_hi, p_slot, q_slot = (int(sys.argv[6]), int(sys.argv[7]), int(sys.argv[8]),
                                        int(sys.argv[9]))
seeds = json.loads(sys.argv[10])
data = Path(blob).read_bytes()
spec = support.simspec.SimSpec.parse(src)
entry = int(Path(blob + ".entry").read_text(encoding="ascii"), 16)
sim = support.Host(spec, data, entry, verbose=False, budget=20,
                    stub_path=support.sidecar_path_for(blob))
support.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
tick = ctypes.c_int(-1)
sim.setup()
base = spec.addr("SIMULATION_STATE")
try:
    layout = json.loads(Path(blob).with_suffix(".json").read_text(encoding="utf-8"))
    section, = [s for s in layout["sections"] if s["obj"] == 0 and s["name"] == ".text"]
    lo = region_lo + layout["line_offset"]
    hi = region_hi + layout["line_offset"]
    sites, line = [], None
    for row in Path(blob).with_suffix(".asm").read_text(encoding="utf-8").splitlines():
        m = re.search(r"\\.si:(\\d+)", row)
        if m:
            line = int(m.group(1))
        s = re.fullmatch(r"\\s*([0-9a-f]+):\\s+([0-9a-f ]+)\\tdiv\\s+%\\w+\\s*", row)
        if line is not None and lo <= line <= hi and s:
            sites.append((section["blob_off"] + int(s.group(1), 16),
                          bytes.fromhex(s.group(2).replace(" ", ""))))
    if not sites:
        raise SystemExit("region %d..%d (shifted %d..%d) has no div" % (region_lo, region_hi, lo, hi))
    cmds = ["set $tickaddr = (int *)%#x\\n" % ctypes.addressof(tick)]
    for off, code in sites:
        assert data[layout["header_len"] + off:layout["header_len"] + off + len(code)] == code
        cmds.append("""break *%#x
commands
  silent
  printf "HIT %%d\\\\n", *$tickaddr
  continue
end
""" % (sim.code_alloc + off))
    Path(r"{gdb_path}").write_text("".join(cmds), encoding="ascii")
    for slot, val in seeds:
        ctypes.memmove(base + slot, int(val).to_bytes(8, "little"), 8)
    ctypes.WinDLL("kernel32").DebugBreak()
    seen = []
    for n, (p, q) in enumerate(pq):
        tick.value = n
        for slot, val in ((p_slot, p), (q_slot, q)):
            ctypes.memmove(base + slot, int(val).to_bytes(8, "little"), 8)
        snap = sim.tick(n)
        seen.append([ctypes.c_uint64.from_address(base + y_slot).value,
                     ctypes.c_uint64.from_address(base + z_slot).value,
                     snap["sim_cycle"], snap["reason"]])
        print("TICK %d %r" % (n, seen[-1]), flush=True)
finally:
    tick.value = -1
    sim.close()
print("SEEN " + json.dumps(seen))
'''


def run_arm(program: Path, blob: Path, fixture: Path,
            work: Path) -> tuple[list[list[int]], list[int]]:
    work.mkdir(parents=True, exist_ok=True)
    harness, gdb_path = (work / "harness.py").resolve(), (work / "sites.gdb").resolve()
    harness.write_text(HARNESS.format(host_dir=HOST_DIR, host_py=HOST_DIR / "host.py",
                                      gdb_path=gdb_path), encoding="utf-8")
    cmd = [tool("gdb"), "-nx", "-batch", "-ex", "set pagination off", "-ex", "set confirm off",
           "-ex", "run", "-ex", f"source {gdb_path.as_posix()}", "-ex", "continue", "-ex", "kill",
           "--args", sys.executable, harness, program.resolve(), Path(blob).resolve(), json.dumps(PQ),
           str(2000), str(2008), str(region_span(program)[0]), str(region_span(program)[1]),
           str(state_slot(fixture, "p")), str(state_slot(fixture, "q")),
           json.dumps(seeds(fixture))]
    r = run(cmd, cwd=work)
    hits: dict[int, int] = {}
    seen: list[list[int]] = []
    for line in r.stdout.splitlines():
        if line.startswith("HIT "):
            n = int(line.split()[1])
            hits[n] = hits.get(n, 0) + 1
        elif line.startswith("SEEN "):
            seen = json.loads(line[5:])
    if not seen:
        print(r.stdout[-4000:], r.stderr[-4000:], file=sys.stderr)
        raise SystemExit("宿主没跑出逐拍结果")
    return seen, [hits.get(n, 0) for n in range(len(PQ))]


SINGLE = '''import ctypes, json, re, sys, importlib.util
from pathlib import Path
def load(p, n):
    s = importlib.util.spec_from_file_location(n, p)
    m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m
sys.path.insert(0, r"{host_dir}")
support = load(r"{host_py}", "host")
src, blob, target = sys.argv[1], sys.argv[2], int(sys.argv[3])
y_slot, z_slot, diag_slot, counter_slot = (int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6]),
                                           int(sys.argv[7]))
p_slot, q_slot, pv, qv = (int(sys.argv[8]), int(sys.argv[9]), int(sys.argv[10]), int(sys.argv[11]))
seeds = json.loads(sys.argv[12])
ysrc, zsrc = int(sys.argv[14]), int(sys.argv[15])
# 源行号 → 产物行号（`--debug-info` 的行表带 stdlib 前缀偏移）。
data = Path(blob).read_bytes()
spec = support.simspec.SimSpec.parse(src)
entry = int(Path(blob + ".entry").read_text(encoding="ascii"), 16)
sim = support.Host(spec, data, entry, verbose=False, budget=30,
                    stub_path=support.sidecar_path_for(blob))
support.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
sim.setup()
base = spec.addr("SIMULATION_STATE")
rd = lambda slot: ctypes.c_uint64.from_address(base + slot).value
try:
    for slot, val in seeds:
        ctypes.memmove(base + slot, int(val).to_bytes(8, "little"), 8)
    for slot, val in ((p_slot, pv), (q_slot, qv)):
        ctypes.memmove(base + slot, int(val).to_bytes(8, "little"), 8)
    # 断点计数：只记「这两条 store 语句各执行了几次」，不读值。
    # 为什么不能用值比较：单次 run 里 p/q 恒定，「停机拍没写」读到的就是上一拍的同值。
    # 为什么不能用 watchpoint：watchpoint 只在值**变化**时触发，恒定值只报一次。
    nl = chr(10)
    layout = json.loads(Path(blob).with_suffix(".json").read_text(encoding="utf-8"))
    ysrc += layout["line_offset"]
    zsrc += layout["line_offset"]
    section, = [s for s in layout["sections"] if s["obj"] == 0 and s["name"] == ".text"]
    rows = Path(blob).with_suffix(".asm").read_text(encoding="utf-8", errors="replace").splitlines()
    sites, line = {}, None
    for row in rows:
        m = re.search(r"[.]si:([0-9]+)", row)
        if m:
            line = int(m.group(1))
        if line in (ysrc, zsrc):
            m2 = re.match(r"[ 	]*([0-9a-f]+):", row)
            if m2 and "	mov" in row:
                sites.setdefault(line, []).append(section["blob_off"] + int(m2.group(1), 16))
    cmds = []
    for tag, src_line in (("WY", ysrc), ("WZ", zsrc)):
        # 某条 store 被改写掉时它没有站点：计数自然是 0，判据会当场看见「少写」。
        for off in sites.get(src_line, []):
            cmds.append(nl.join(["break *%#x" % (sim.code_alloc + off),
                                  "commands", "  silent",
                                  '  printf "' + tag + chr(92) + 'n"', "  continue", "end", ""]))
    Path(sys.argv[13]).write_bytes("".join(cmds).encode("ascii"))
    ctypes.WinDLL("kernel32").DebugBreak()
    snap = sim.tick(target)
    print("ONE " + json.dumps({"reason": snap["reason"], "sim_cycle": snap["sim_cycle"],
                               "counter": rd(counter_slot), "diag": rd(diag_slot),
                               "y": rd(y_slot), "z": rd(z_slot)}), flush=True)
finally:
    sim.close()
'''


def run_once(program: Path, blob: Path, fixture: Path, work: Path, target: int,
             pv: int, qv: int) -> dict:
    """**一次** run（target 超过停机点），读回执行计数、诊断拍号、两个输出与**写入次数**。

    为什么必须一次 run：每拍重发 run 的写法无法区分「停机生效」与「停机没生效」—— 两次 run
    之间拍号与批次状态都被重新驱动，停机会被下一次 run 掩盖。

    为什么还要数写入次数：单次 run 里 `p`/`q` 恒定，「停机拍没写」读到的就是上一拍的同值，
    值比对区分不出来（顶层复核的状态反例）。写入次数与值无关：正常臂在 -1..halt_tick 每拍都写，
    漏掉停机拍就少两次。
    """
    work.mkdir(parents=True, exist_ok=True)
    harness = (work / "single.py").resolve()
    gdb_path = (work / "single.gdb").resolve()
    harness.write_text(SINGLE.replace("{host_dir}", str(HOST_DIR))
                        .replace("{host_py}", str(HOST_DIR / "host.py")), encoding="utf-8")
    cmd = [tool("gdb"), "-nx", "-batch", "-ex", "set pagination off", "-ex", "set confirm off",
           "-ex", "run", "-ex", f"source {gdb_path.as_posix()}", "-ex", "continue", "-ex", "kill",
           "--args", sys.executable, harness, program.resolve(), Path(blob).resolve(), str(target),
           str(2000), str(2008), str(diag_slot(fixture)), str(run_counter_slot(fixture)),
           str(state_slot(fixture, "p")), str(state_slot(fixture, "q")), str(pv), str(qv),
           json.dumps(seeds(fixture)), str(gdb_path),
           str(effect_line(program, 2000)), str(effect_line(program, 2008))]
    r = run(cmd, cwd=work)
    got = None
    writes = {"WY": 0, "WZ": 0}
    for line in r.stdout.splitlines():
        if line.startswith("ONE "):
            got = json.loads(line[4:])
        elif line.strip() in writes:
            writes[line.strip()] += 1
    if got is None:
        print(r.stdout[-4000:], r.stderr[-4000:], file=sys.stderr)
        raise SystemExit("单次 run 没有返回结果")
    got["writes_y"], got["writes_z"] = writes["WY"], writes["WZ"]
    return got


def effect_line(program: Path, slot: int) -> int:
    """已发射 `.si` 里 `store(#SIMULATION_STATE + <slot>, ...)` 的行号（1 基）。"""
    needle = f"store(#SIMULATION_STATE + {slot},"
    for no, line in enumerate(fixture_lines(program), 1):
        if needle in line:
            return no
    raise SystemExit(f"{program} 里没有对槽 {slot} 的 store")


def diag_slot(path: Path) -> int:
    for line in fixture_lines(path):
        t = line.split("#", 1)[0].split()
        if t[:1] == ["effect"] and len(t) >= 3 and t[1] == "diag":
            return int(t[2])
    raise SystemExit(f"夹具 {path} 没有 diag 效果")


def run_counter_slot(path: Path) -> int:
    for line in fixture_lines(path):
        t = line.split("#", 1)[0].split()
        if t[:1] == ["run_counter"]:
            return int(t[1])
    raise SystemExit(f"夹具 {path} 没有 run_counter")


def xy(seen) -> list[list[int]]:
    return [[row[0], row[1]] for row in seen]


# ---------------------------------------------------------------- 夹具变体

def replay_fixture(work: Path) -> Path:
    """附加一个**无条件**读者（`replay f -`）：守卫恒真，但仍必须每拍恰好一次。"""
    out, seen_replay = [], False
    for line in fixture_lines(TESTDATA / "shared_div.txt"):
        t = line.split("#", 1)[0].split()
        if t[:2] == ["reader", "replay"] and not seen_replay:
            seen_replay = True
            line = "reader replay f -"
        out.append(line)
    dest = work / "fx_replay.txt"
    dest.write_text("\n".join(out) + "\n", encoding="utf-8")
    return dest


def halt_fixture(work: Path) -> Path:
    """钉住第 3 拍 `halt`。基础夹具（`shared_div.txt`）里已经有 `halt_tick 3` 与 `effect halt`，
    所以这里只把 `halt_tick` 写成判据用的值，不再插入第二份 —— 否则生成稿会有两个 halt 块，
    改掉其中一处停机仍然生效（这正是被退回的那个反例形状）。"""
    out = []
    for line in fixture_lines(TESTDATA / "shared_div.txt"):
        t = line.split("#", 1)[0].split()
        out.append(f"halt_tick {HALT_TICK}" if t[:1] == ["halt_tick"] else line)
    dest = work / "fx_halt.txt"
    dest.write_text("\n".join(out) + "\n", encoding="utf-8")
    return dest


def variant(base: Path, dest: Path, edits: dict[str, str]) -> Path:
    """按**整行文本**改写夹具（只给判据造负例；规划器本身只吃记录）。
       键是原行 strip 后的文本，值可含多行（`\n` 分隔）。"""
    out = [edits.get(line.strip(), line) for line in fixture_lines(base)]
    dest.write_text("\n".join(out) + "\n", encoding="utf-8")
    return dest


# ---------------------------------------------------------------- 判据组

def group_plan(work: Path) -> None:
    """判定：正例与四类拒绝。拒绝必须给原因，不许静默原样。"""
    base = TESTDATA / "shared_div.txt"
    got = plan(base, work / "plan_base")
    if got["plan"] == "shared_guard" and got["guard"] == "p||q":
        ok(f"正例判成 shared_guard（guard={got['guard']}）")
    else:
        fail(f"正例判成 {got['plan']} guard={got['guard']}")

    got = plan(replay_fixture(work), work / "plan_replay")
    if got["plan"] == "unconditional":
        ok("有读者无条件时判成 unconditional（守卫恒真，每拍仍恰好一次）")
    else:
        fail(f"无条件读者判成 {got['plan']}")

    cases = [
        ("branch_only", "guard q value", "guard q branch_only"),
        ("f_derived", "guard q value", "guard q f_derived"),
        ("stale_version", "reader replay f q", "reader replay f q\nstep write 1216 v1"),
        ("unknown_call", "reader replay f q", "reader replay f q\nstep call probe"),
    ]
    for tag, old, new in cases:
        v = variant(base, work / f"fx_{tag}.txt", {old: new})
        got = plan(v, work / f"plan_{tag}")
        if got["plan"] == "keep_original" and got["reasons"]:
            ok(f"{tag} 被拒：{got['reasons'][0]}")
        else:
            fail(f"{tag} 没有被拒（{got['plan']}）")


def group_primary(work: Path) -> None:
    """正例：合并守卫。输出对参考、机器码计数 `0/1/1/1`；对照臂 `4/4/4/4`。"""
    base = TESTDATA / "shared_div.txt"
    ref = reference(base)
    if ref != EXPECTED_XY:
        fail(f"独立参考 {ref} ≠ 门禁固定真值 {EXPECTED_XY}")
        return
    ok(f"独立参考对上固定真值 {EXPECTED_XY}")

    out = work / "primary"
    plan(base, out)
    program = out / "shared_div.si"
    blob, _ = compile_arm(program, out, "shared_div")
    seen, calls = run_arm(program, blob, base, out)
    if xy(seen) != ref:
        fail(f"合并守卫臂输出 {xy(seen)} ≠ 参考 {ref}")
    else:
        ok(f"合并守卫臂输出对上参考 {ref}")
    if calls != EXPECTED_CALLS:
        fail(f"合并守卫臂机器码 div 命中 {calls} ≠ {EXPECTED_CALLS}")
    else:
        ok(f"合并守卫臂机器码 div 命中 {calls}")

    out_b = work / "baseline"
    plan(base, out_b, "--baseline")
    program_b = out_b / "shared_div.si"
    blob_b, _ = compile_arm(program_b, out_b, "shared_div")
    seen_b, calls_b = run_arm(program_b, blob_b, base, out_b)
    if xy(seen_b) != ref:
        fail(f"对照臂输出 {xy(seen_b)} ≠ 参考 {ref}")
    else:
        ok("对照臂输出对上参考（先算再选）")
    # 对照臂每拍无条件算一次：命中数 = 拍数。
    if calls_b != [1, 1, 1, 1]:
        fail(f"对照臂机器码 div 命中 {calls_b} ≠ [1,1,1,1]")
    else:
        ok(f"对照臂机器码 div 命中 {calls_b}（每拍无条件一次）")

    fx_r = replay_fixture(work)
    out_r = work / "replay"
    plan(fx_r, out_r)
    program_r = out_r / "shared_div.si"
    blob_r, _ = compile_arm(program_r, out_r, "shared_div")
    seen_r, calls_r = run_arm(program_r, blob_r, fx_r, out_r)
    if xy(seen_r) != ref:
        fail(f"附加无条件读者臂输出 {xy(seen_r)} ≠ 参考 {ref}")
    else:
        ok("附加无条件读者臂输出对上参考")
    if calls_r != EXPECTED_CALLS_REPLAY:
        fail(f"附加无条件读者臂机器码 div 命中 {calls_r} ≠ {EXPECTED_CALLS_REPLAY}")
    else:
        ok(f"附加无条件读者臂机器码 div 命中 {calls_r}")


def group_mutant(work: Path) -> None:
    """必败负例：只按第一个读者守卫。必须被**独立对照**击穿，不靠最终值碰巧相同。"""
    base = TESTDATA / "shared_div.txt"
    ref = reference(base)
    out = work / "narrow"
    got = plan(base, out, "--option", "narrow_first")
    if got["plan"] != "shared_guard":
        fail(f"单护卫负例没被判成 shared_guard（{got['plan']}）")
        return
    program = out / "shared_div.si"
    blob, _ = compile_arm(program, out, "shared_div")
    seen, calls = run_arm(program, blob, base, out)
    if xy(seen) == ref:
        fail("单护卫臂输出与参考相同 —— 这条负例没有击穿任何东西（判据失效）")
    else:
        ok(f"单护卫臂输出 {xy(seen)} 与参考 {ref} 不同（被独立对照击穿）")
    if calls == EXPECTED_CALLS:
        fail(f"单护卫臂计数 {calls} 与正例相同 —— 无法区分")
    else:
        ok(f"单护卫臂计数 {calls} ≠ 合并守卫 {EXPECTED_CALLS}")


def group_halt(work: Path) -> None:
    """停机判据：**一次** target 超过停机点的 run，核对首次停机、同拍提交、后续拍未执行。

    这条组原先每拍重发一次 run，因此无法证明停机：两次 run 之间拍号与批次状态被重新驱动，
    「halt 生效」与「halt 根本没生效」得到的逐拍输出完全一样（顶层复核已用
    `if cycle == 999` 的改写版证明这种写法全绿）。现在改成一次 run + 三个独立不变量：

    | 不变量 | 含义 |
    |---|---|
    | `run_counter == halt_tick + 2` | 单拍体只执行了 halt 拍及其之前，**后续拍没有发生**（`cycle` 初值 -1，所以 -1..halt_tick 共 halt_tick+2 次） |
    | `diag == halt_tick` | 停机那一拍的诊断已提交 |
    | `y,z` 与参考在该拍的值相同 | 同拍的 `state` 写入也提交了（不是提前返回） |
    """
    fx = halt_fixture(work)
    out = work / "halt"
    plan(fx, out)
    program = out / "shared_div.si"
    body = program.read_text(encoding="utf-8")
    if "halt()" not in body:
        fail("halt 没有被发射")
        return
    blob, _ = compile_arm(program, out, "shared_div")
    # 一次 run，目标远超停机点（9 拍 vs halt_tick=3）。p/q 全开，让该拍确有可观察输出。
    target = HALT_TICK + 5
    got = run_once(program, blob, fx, out, target, 1, 1)
    ref = reference(fx)

    # `cycle` 初值 -1（`reset_sim`），所以执行到 halt 拍共 halt_tick + 2 次；一路跑到 target 则是
    # target + 1 次。两个数差着 target - halt_tick，任何「停机没生效」都跑不出期望值。
    want_calls = HALT_TICK + 2
    if got["counter"] == want_calls:
        ok(f"首次在第 {HALT_TICK} 拍停止（单拍体执行 {got['counter']} 次，目标 {target} 拍）")
    else:
        fail(f"停机没有生效：单拍体执行 {got['counter']} 次（目标 {target} 拍，期望 "
             f"{want_calls} 次）")

    if got["diag"] == HALT_TICK:
        ok(f"停机拍的诊断已提交（diag={got['diag']}）")
    else:
        fail(f"停机拍的诊断错误：diag={got['diag']}，期望 {HALT_TICK}")

    # 同一拍**确实发生**了那两次写入：单次 run 里 p/q 恒定，值比对区分不出「没写」与
    # 「上一拍写过同值」（顶层复核正是这样绕过值判据的）。所以这里数机器码层面这两条 store
    # 各执行了几次 —— 正常臂在 -1..halt_tick 每拍都写，包进条件里就少一次。
    want_writes = HALT_TICK + 2
    if [got["writes_y"], got["writes_z"]] == [want_writes, want_writes]:
        ok(f"停机拍的那两次 state 写入确实发生（两槽各 {want_writes} 次）")
    else:
        fail(f"state 写入次数不对：{[got['writes_y'], got['writes_z']]} ≠ "
             f"{[want_writes, want_writes]}（停机漏写会少一次）")

    want = ref[HALT_TICK]
    if [got["y"], got["z"]] == want:
        ok(f"停机拍读到的 state 与参考一致 {[got['y'], got['z']]} == {want}")
    else:
        fail(f"停机拍读到的 state 不对：{[got['y'], got['z']]} ≠ {want}")

    # 同一次 run 内仍要证明「计算真的被执行了」（否则停机判据会被空转满足）。
    seen, calls = run_arm(program, blob, fx, out)
    if xy(seen) != ref:
        fail(f"halt 臂逐拍输出 {xy(seen)} ≠ 参考 {ref}")
    else:
        ok(f"halt 臂逐拍输出对上参考 {ref}（同拍效果仍提交）")
    if calls != EXPECTED_CALLS:
        fail(f"halt 臂机器码 div 命中 {calls} ≠ {EXPECTED_CALLS}")
    else:
        ok(f"halt 臂机器码 div 命中 {calls}")


def group_halt_mutant(work: Path) -> None:
    """必败负例：把生成稿的停机条件改成不可达（`cycle == 999`），停机组必须变红。"""
    out = work / "halt_unreachable"
    plan(halt_fixture(work), out)
    program = out / "shared_div.si"
    text = program.read_text(encoding="utf-8")
    needle = f"if cycle == {HALT_TICK} {{"
    if needle not in text:
        fail(f"生成稿里没有 {needle!r}，反射例无法构造")
        return
    broken = out / "halt_unreachable.si"
    broken.write_text(text.replace(needle, "if cycle == 999 {", 1), encoding="utf-8")
    blob, _ = compile_arm(broken, out, "shared_div")
    fx = halt_fixture(work)
    got = run_once(broken, blob, fx, out, HALT_TICK + 5, 1, 1)
    if got["counter"] == HALT_TICK + 2:
        fail(f"停机不可达的改写版仍报「停在第 {HALT_TICK} 拍」—— 判据无法击穿")
    elif got["counter"] == HALT_TICK + 5 + 1:
        ok(f"停机不可达的改写版被执行计数击穿（counter={got['counter']}，一路跑到目标）")
    else:
        fail(f"停机不可达的改写版计数 {got['counter']} 既不是停机值也不是目标值")


def group_state_mutant(work: Path) -> None:
    """必败负例：把两条 `state` store 包进 `if cycle != halt_tick`，同拍提交判据必须变红。

    这条负例针对「只比值」的漏洞：单次 run 里 p/q 恒定，漏写停机拍后读到的仍是上一拍的
    同值，所以比值会漏判。判据看「这两条 store 各执行了几次」，与该值是否巧合相同无关。
    """
    fx = halt_fixture(work)
    out = work / "state_mutant"
    plan(fx, out)
    program = out / "shared_div.si"
    slots = (2000, 2008)
    wrapped = []
    guard = None
    for line in program.read_text(encoding="utf-8").splitlines():
        if any("store(#SIMULATION_STATE + %d," % slot in line for slot in slots):
            guard = " " * (len(line) - len(line.lstrip()))
            wrapped.append(guard + "if cycle != %d {" % HALT_TICK)
            wrapped.append(line)
            wrapped.append(guard + "}")
        else:
            wrapped.append(line)
    if guard is None:
        fail("生成稿里找不到两条 state store，反射例无法构造")
        return
    broken = out / "shared_div.mutant.si"
    broken.write_text("\n".join(wrapped) + "\n", encoding="utf-8")
    blob, _ = compile_arm(broken, out, "shared_div")
    got = run_once(broken, blob, fx, out, HALT_TICK + 5, 1, 1)
    want = HALT_TICK + 2
    writes = [got["writes_y"], got["writes_z"]]
    if writes == [want, want]:
        fail("漏写停机拍的改写版仍报「两槽各 %d 次」—— 同拍提交判据无法击穿" % want)
    else:
        ok("漏写停机拍的改写版被写入次数击穿 %r != %r" % (writes, [want, want]))

def group_fallback(work: Path) -> None:
    """拒绝时：完整 `.si` == 外壳 + 原稿片段（逐字节）。"""
    base = TESTDATA / "shared_div.txt"
    scaffold = (TESTDATA / "scaffold.si").read_text(encoding="utf-8")
    fragment = (TESTDATA / "fragment.si").read_text(encoding="utf-8")
    expect = scaffold.replace("__TICK_PLAN_BODY__", fragment, 1)

    v = variant(base, work / "fx_reject.txt", {"guard q value": "guard q branch_only"})
    out = work / "fallback"
    got = plan(v, out)
    if got["plan"] != "keep_original":
        fail(f"拒绝用例没有判成 keep_original（{got['plan']}）")
        return
    program = (out / "shared_div.si").read_text(encoding="utf-8")
    if program == expect:
        ok("拒绝时整份 `.si` 与外壳+原稿片段逐字节相同")
    else:
        fail(f"拒绝时字节不同（{len(program)} vs {len(expect)}）")


def _instruction_rows(asm: Path) -> list[tuple[int, str, str]]:
    """`(地址, 助记符, 操作数)`；只取带反汇编的行。"""
    rows = []
    for line in asm.read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(?:[0-9a-f]{2} )+\s*	([a-z][a-z0-9]*)\s*(.*)$", line)
        if m:
            rows.append((int(m.group(1), 16), m.group(2), m.group(3).strip()))
    return rows


def div_sites(asm: Path) -> list[int]:
    """反汇编里每条 `div` 指令的地址。`div` 输入含越界/除零路径，所以一条源语句可能出两条。"""
    return [addr for addr, mnem, _ in _instruction_rows(asm) if mnem == "div"]


def skippable_block(asm: Path, site: int) -> bool:
    """`div` 是否处在一个**可被条件跳转绕过**的块里。

    判法：存在一条**向后**的条件跳转 `J`（`J < div`、目标 `<= div`），且 `J` 与 `div` 之间没有
    无条件 `jmp`。向后条件跳转的语义正是「条件为假时整段跳过」，而中间插进无条件 `jmp` 说明
    那段代码另有入口，条件跳转并不守着它。

    这条是**形态**判据，只说明「跳过是可能的」；「每拍实际执行几次」由 `paths` 组的机器码命中
    计数回答 —— 两者必须同时成立，任一单独都不够。
    """
    rows = _instruction_rows(asm)
    for addr, mnem, ops in rows:
        if addr >= site:
            break
        if mnem in ("jmp", "jmpq") or not mnem.startswith("j"):
            continue
        m = re.match(r"^([0-9a-f]+)", ops)
        if m is None:
            continue
        target = int(m.group(1), 16)
        if target >= addr or target > site:
            continue
        between = [a for a, mm, _ in rows if addr < a < site and mm in ("jmp", "jmpq")]
        if not between:
            return True
    return False


def group_disasm(work: Path) -> None:
    """反汇编配对：证明「少执行」来自**实际分支**，不是只有文本分支。"""
    guard_asm = work / "primary" / "shared_div.asm"
    base_asm = work / "baseline" / "shared_div.asm"
    if not (guard_asm.exists() and base_asm.exists()):
        fail("缺反汇编（先跑 primary 组）")
        return
    g_sites = div_sites(guard_asm)
    b_sites = div_sites(base_asm)
    if not g_sites or not b_sites:
        fail(f"反汇编里找不到 div（guard={g_sites} base={b_sites}）")
        return
    ok(f"反汇编：guard 臂 div @{[hex(a) for a in g_sites]}，base 臂 div @{[hex(a) for a in b_sites]}")
    # 一条源语句会发射两条 `div`（窄/宽除数各一条），每条都独立计数；这里只看形态，
    # 所以要求「至少一条在可跳过块里」而不是「全部」—— 具体执行了几次由 `paths` 组给答案。
    if any(skippable_block(guard_asm, site) for site in g_sites):
        ok(f"guard 臂存在可被条件跳转绕过的 div 站点 "
           f"{[hex(s) for s in g_sites if skippable_block(guard_asm, s)]}")
    else:
        fail("guard 臂没有任何 div 在可跳过块里 —— 与计数结果矛盾")


GROUPS = {
    "plan": group_plan,
    "primary": group_primary,
    "disasm": group_disasm,
    "mutant": group_mutant,
    "halt": group_halt,
    "halt_mutant": group_halt_mutant,
    "state_mutant": group_state_mutant,
    "fallback": group_fallback,
}


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="S1 离线计划切片验收壳")
    ap.add_argument("--only", default="", help="逗号分隔的组名：" + ",".join(GROUPS))
    ap.add_argument("--work", type=Path, default=DEFAULT_WORK)
    ap.add_argument("--json", type=Path, default=None, help="机器可读摘要落点")
    args = ap.parse_args(argv)

    for stream in (sys.stdout, sys.stderr):  # 控制台是 GBK，中文会花
        rec = getattr(stream, "reconfigure", None)
        if rec:
            rec(encoding="utf-8", errors="replace")
    preflight()
    args.work.mkdir(parents=True, exist_ok=True)
    names = [n for n in (args.only.split(",") if args.only else list(GROUPS)) if n]
    for name in names:
        if name not in GROUPS:
            print(f"FAIL  不认识的组 {name}", file=sys.stderr)
            return 2
        print(f"---- {name}")
        GROUPS[name](args.work)

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps({"failures": FAILURES, "groups": names,
                                         "work": str(args.work)},
                                        ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    if FAILURES:
        print(f"\nFAIL  {len(FAILURES)} 项不通过")
        return 1
    print("\nPASS  全部判据通过")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
