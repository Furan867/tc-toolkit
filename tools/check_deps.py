#!python3
"""`native/facility/` 的目录依赖方向（设施 v6 设计 §3）。

扫 `#include "..."` 建目录图，比对允许表，越界的边报出来。

口径：按**实现住在哪个文件**判，不按「这个符号名有没有出现」判
----------------------------------------------------------------
一个组的功能实体是它的实现文件（`.cc`，以及 `attach/` 下的生成物 `.c`），头文件只是声明。
所以 `capture/capture.hh` 里出现 `tc_point` 不算 `capture → attach` 的边 —— 那是形状复用，
不是实现调用。只数实现文件里的 include。

只统计 `facility/` 内部的边：`hook.h` / `ring.h` / `forward.h` / `<windows.h>` 不归本表管。

允许表（设计 §3）
-----------------
    include/   ← 谁都可以 include（依赖根）
    core/      ← 只依赖 include/
    attach/    ← 依赖 include/ core/ capture/
    invoke/    ← 依赖 include/ core/ attach/
    worker/    ← 依赖 include/ core/
    capture/   ← 依赖 include/ core/
    control/   ← 依赖 include/ core/ invoke/ attach/ capture/
    lifecycle/ ← 依赖以上全部

上面那张表是严格分层（无环）。`APPROVED_BIDIRECTIONAL` 是**额外**的放行，只装设计里明确
记为「这两处不硬拆」的那一对 `control ↔ lifecycle`：控制面要翻产品级开关
（`tc_facility_product_set_active` 在 lifecycle），生命周期要开管道（`ipc_pipe_open` 在
control）。单独列出来而不是塞进层表，是为了让「这条反向边是批准过的」与「这条是漏网的」
在代码里长得不一样 —— 塞进去之后两者就分不清了。

容量常量单独判：`include/tc_capacity.h` 是唯一拼写处。四个宏各自只能有一个定义处，
少了也算违规 —— 少了说明这个头已经不承担那条约束了。

自验（`--self-test`）
---------------------
1. 扫**当前**工作区：必须干净。不然这一步就等于没判（比如解析器其实什么都没解析出来）。
2. 临时目录里造一棵合法树，逐条注入违规：未声明的边、被禁的反向边、重复的容量宏。
   每条都必须报出来（→ 非 0 退出）。
3. 同一棵树上再放一条合法边，必须不报 —— 只会喊「违规」的检查器同样等于没有。
4. 重组前那三个环（`facility↔dispatch`、`facility↔call`、`control↔lifecycle`）：用当时的
   模块划分跑一遍，前两个必须报，第三个必须不报。

第 4 条为什么要造树：重组前设施全在**一个平目录**里，模块关系是「两份实现都 include
同一个 `facility_internal.h`」—— 那个头的声明并集就是环本身。只扫 include 的图看不出环
（两边都指向同一个节点，不是互相指向），所以那一版的环不是目录图能表达的，得靠读符号。
这也正是设计 §3 要求「`facility_internal.h` 拆开、每目录一个内部头」的原因：拆完之后环才变成
目录图上的一条反向边，能被机器判。`HISTORICAL_TREE` 把当时那三条关系按模块名落成目录图，
验的是「重组之后这三个环里哪两个会被抓到」。

退出码
------
    0 = 没有违规（`--self-test` 时 = 自验全过）
    1 = 有违规，或自验某一项不符
    2 = 跑不起来（缺目录）
"""
from __future__ import annotations

import argparse
import contextlib
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast

# Windows 下 stdout 走管道时默认 GBK，中文会乱码
for _stream in (sys.stdout, sys.stderr):
    with contextlib.suppress(Exception):
        cast(Any, _stream).reconfigure(encoding="utf-8", errors="replace")

EXIT_OK = 0
EXIT_FAILED = 1
EXIT_UNKNOWN = 2

REPO_ROOT = Path(__file__).resolve().parent.parent
FACILITY = REPO_ROOT / "native" / "facility"

# 依赖图的节点 = 目录名。`include` 是依赖根，没有任何它能指向的组。
GROUPS = ("include", "core", "attach", "invoke", "worker", "capture", "control", "lifecycle")

# 允许表：键 → 它能依赖的组。不在这张表里的边就是违规。
ALLOWED = {
    "include": frozenset(),
    "core": frozenset({"include"}),
    "attach": frozenset({"include", "core", "capture"}),
    "invoke": frozenset({"include", "core", "attach"}),
    "worker": frozenset({"include", "core"}),
    "capture": frozenset({"include", "core"}),
    "control": frozenset({"include", "core", "invoke", "attach", "capture"}),
    "lifecycle": frozenset({"include", "core", "attach", "invoke", "worker", "capture"}),
}

# 设计 §3 记下的「解决不了就先不拆」：控制面要翻产品级开关（`tc_facility_product_set_active`
# 在 lifecycle），生命周期要开管道（`ipc_pipe_open` 在 control）。两个方向都放行，别的一概不许。
APPROVED_BIDIRECTIONAL = frozenset({
    ("control", "lifecycle"),
    ("lifecycle", "control"),
})

# 容量常量的唯一拼写处。
CAPACITY_HEADER = "include/tc_capacity.h"
CAPACITY_MACROS = ("TC_MAX_POINTS", "TC_MAX_PRODUCTS", "PRODUCT_BUSY_SLOTS", "TC_MAX_ARGS")

INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)
DEFINE_RE = re.compile(r"^\s*#\s*define\s+(\w+)", re.MULTILINE)


@dataclass(frozen=True)
class Edge:
    """一条目录依赖边：`src` 的实现文件 include 了 `dst` 的头。"""

    src: str
    dst: str
    where: str          # `attach/dispatch.cc:6` —— 报违规时能直接跳过去
    include: str        # 原始 include 拼写


@dataclass
class ScanResult:
    edges: list[Edge]
    violations: list[str]
    capacity: list[str]
    files: int
    # 头文件层的 include，**不进判据**（按设计 §3 的口径：只看实现住在哪）。列出来是因为
    # 它们是真存在的形状共享（`worker.hh` 要 `agent_pump_task`、`capture.hh` 要 `tc_point`），
    # 不列的话读者分不清「检查器看过并放行」与「检查器根本没看」。
    shape_edges: list[Edge]


def _is_implementation(path: Path) -> bool:
    """实现文件 = `.cc`，或 `attach/` 下生成物那种 `.c`。头文件（`.h`/`.hh`）只是声明。"""
    return path.suffix in (".cc", ".c")


def _resolve(spelling: str, facility: Path) -> Path | None:
    """按 `-Ifacility/include` 与 `-Ifacility` 两条根找这个 include 指向的文件。"""
    for candidate in (facility / spelling, facility / "include" / spelling):
        if candidate.is_file():
            return candidate
    return None


def _group_of(spelling: str, target: Path, facility: Path) -> str:
    """include 拼写（或它落到的文件）属于哪个组。

    裸名（`facility.h`）只可能来自 `-Ifacility/include`，所以那都是 `include` 组。
    """
    head, sep, _ = spelling.partition("/")
    if sep and head in GROUPS:
        return head
    parent = target.parent.relative_to(facility).as_posix()
    return parent if parent in GROUPS else "include"


def scan(facility: Path) -> ScanResult:
    """扫一棵设施树。`facility` 是 `native/facility` 那个目录（自验时是临时树）。"""
    if not facility.is_dir():
        raise FileNotFoundError(f"没有这个目录：{facility}")

    edges: list[Edge] = []
    shape_edges: list[Edge] = []
    files = 0
    definitions: dict[str, list[str]] = {macro: [] for macro in CAPACITY_MACROS}

    for path in sorted(facility.rglob("*")):
        if not path.is_file() or path.suffix not in (".c", ".cc", ".h", ".hh"):
            continue
        files += 1
        rel = path.relative_to(facility).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")

        for macro in DEFINE_RE.findall(text):
            if macro in definitions:
                definitions[macro].append(rel)

        src = rel.split("/", 1)[0]
        if src not in GROUPS:
            continue                    # 设施根下的散文件不属于任何组
        bucket = edges if _is_implementation(path) else shape_edges
        for match in INCLUDE_RE.finditer(text):
            spelling = match.group(1)
            target = _resolve(spelling, facility)
            if target is None:
                continue                # 外部头（hook.h / ring.h / forward.h）
            dst = _group_of(spelling, target, facility)
            if dst == src:
                continue
            line = text.count("\n", 0, match.start()) + 1
            bucket.append(Edge(src, dst, f"{rel}:{line}", spelling))

    violations: list[str] = []
    for edge in edges:
        if edge.dst in ALLOWED.get(edge.src, frozenset()):
            continue
        if (edge.src, edge.dst) in APPROVED_BIDIRECTIONAL:
            continue
        allowed = "、".join(sorted(ALLOWED.get(edge.src, ()))) or "无"
        violations.append(f"{edge.where}  {edge.src} → {edge.dst} 不在允许表里"
                          f"（include \"{edge.include}\"；`{edge.src}` 只许依赖 {allowed}）")

    capacity: list[str] = []
    for macro, where in definitions.items():
        if not where:
            capacity.append(f"{macro} 一处定义都没有：唯一拼写处 {CAPACITY_HEADER} 该给它")
        elif len(where) > 1:
            capacity.append(f"{macro} 定义了 {len(where)} 次：{'、'.join(where)}")
        elif where[0] != CAPACITY_HEADER:
            capacity.append(f"{macro} 定义在 {where[0]}，唯一拼写处是 {CAPACITY_HEADER}")

    return ScanResult(edges=edges, violations=violations, capacity=capacity, files=files,
                      shape_edges=shape_edges)


# ---------------------------------------------------------------- 自验
def _write_tree(root: Path, files: dict[str, str]) -> None:
    for rel, text in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")


# 合法树：容量头给四个宏，每条允许的边各来一条（含已批准的那对反向边）。
VALID_TREE = {
    "include/tc_capacity.h": "".join(f"#define {m} {64 if m == 'TC_MAX_POINTS' else 8}\n"
                                     for m in CAPACITY_MACROS),
    "include/facility.h": '#include "tc_capacity.h"\n',
    "core/core_point.hh": '#include "facility.h"\n',
    "attach/thunk_abi.h": '#include "facility.h"\n',
    "capture/capture.hh": '#include "core/core_point.hh"\n',
    "attach/dispatch.cc": '#include "capture/capture.hh"\n',
    "invoke/call.cc": '#include "attach/thunk_abi.h"\n#include "core/core_point.hh"\n',
    "control/ipc.hh": '#include "facility.h"\n',
    "control/ipc.cc": '#include "lifecycle/lifecycle_internal.hh"\n',
    "lifecycle/lifecycle_internal.hh": '#include "facility.h"\n',
    "lifecycle/lifecycle.cc": '#include "control/ipc.hh"\n#include "invoke/call.cc"\n',
}


def _scan_fixture(tmp: Path, extra: dict[str, str],
                  base: dict[str, str] | None = None) -> ScanResult:
    """在 `tmp` 下新建一棵 `facility/` 树跑一次扫描。每例都从头建，免得上一例的文件漏进来。"""
    root = Path(tempfile.mkdtemp(dir=tmp)) / "facility"
    _write_tree(root, {**(base if base is not None else VALID_TREE), **extra})
    return scan(root)


FIRST_CASE = ("合法树不报", {}, False)
CASES = [
    FIRST_CASE,
    # 未声明的边：core 只许依赖 include/，attach 不在其中
    ("注入未声明的边 core→attach", {"core/bad.cc": '#include "attach/thunk_abi.h"\n'}, True),
    # 被禁的反向边：attach→capture 批准了，capture→attach 没有
    ("注入反向边 capture→attach", {"capture/bad.cc": '#include "attach/thunk_abi.h"\n'}, True),
    # 容量宏的第二处定义
    ("注入重复的容量宏", {"include/alt.h": "#define TC_MAX_ARGS 16\n"}, True),
    # 合法边多来一条也不许报（检查器不能只会喊违规）
    ("再加一条合法边不报", {"worker/w.cc": '#include "core/core_point.hh"\n'}, False),
]

# 重组前那三个环，按**模块**落成目录图。前两个已在前几步断掉（`facility_internal.h` 拆开之后
# 它们根本不成边），第三个是已批准双向边。这三条是设计 §3 与第 7 步判据点名要求报的。
#
# 为什么它是「模块级」树而不是当时的平目录：重组前设施是平的（没有分组目录），`facility.cc`
# 与 `dispatch.cc` 都 include 同一个 `facility_internal.h` —— 那不是目录图上的环（两边指向
# 同一个节点），是**声明并集**成环，扫 include 看不出来。拆内部头之后环才变成目录边，
# 所以这里验的是「拆完之后这三个环里哪两个会被抓到」。
HISTORICAL_TREE = {
    "include/tc_capacity.h": "".join(f"#define {m} {64 if m == 'TC_MAX_POINTS' else 8}\n"
                                     for m in CAPACITY_MACROS),
    "include/facility.h": '#include "tc_capacity.h"\n',
    # 环 1：facility(lifecycle) ↔ dispatch(attach) —— 已断，两边都不该互相 include
    # 环 2：facility(lifecycle) ↔ call(invoke) —— 已断
    # 环 3：control ↔ lifecycle —— 已批准双向边
    "attach/dispatch.hh": '#include "facility.h"\n',
    "invoke/call.hh": '#include "facility.h"\n',
    "lifecycle/lifecycle_internal.hh": '#include "facility.h"\n',
    "lifecycle/lifecycle.cc": (
        '#include "attach/dispatch.hh"\n'
        '#include "invoke/call.hh"\n'
        '#include "control/ipc.hh"\n'),
    "control/ipc.hh": '#include "facility.h"\n',
    "control/ipc.cc": '#include "lifecycle/lifecycle_internal.hh"\n',
}

# 重组前那三个环里，哪两个今天会被抓（= 如果有人把反向边加回来）。
HISTORICAL_CASES = [
    # 环 1 复活：`dispatch` 反过来要找生命周期的东西
    ("历史环1 facility↔dispatch 复活",
     {"attach/dispatch.cc": '#include "lifecycle/lifecycle_internal.hh"\n'}, True),
    # 环 2 复活
    ("历史环2 facility↔call 复活",
     {"invoke/call.cc": '#include "lifecycle/lifecycle_internal.hh"\n'}, True),
    # 环 3 是设计批准的双向边，两个方向都不得报
    ("历史环3 control↔lifecycle 已批准",
     {"lifecycle/extra.cc": '#include "control/ipc.hh"\n'}, False),
]


def _self_test() -> int:
    print(f"自验 · {Path(__file__).name}")
    failures: list[str] = []

    current = scan(FACILITY)
    ok = not current.violations and not current.capacity
    if not ok:
        failures.append("当前工作区")
    print(f"  {'PASS' if ok else 'FAIL'} {'当前工作区干净':<26} "
          f"{current.files} 个文件 / {len(current.edges)} 条边 / "
          f"{len(current.violations)} 条越界 / {len(current.capacity)} 条容量")
    for line in current.violations + current.capacity:
        print(f"    | {line}")

    with tempfile.TemporaryDirectory() as raw:
        tmp = Path(raw)
        for name, extra, expect_hits in CASES:
            result = _scan_fixture(tmp, extra)
            hits = result.violations + result.capacity
            ok = bool(hits) == expect_hits
            if not ok:
                failures.append(name)
            print(f"  {'PASS' if ok else 'FAIL'} {name:<26} {len(hits)} 条报出"
                  f"（期望{'有' if expect_hits else '无'}）")
            for line in hits:
                print(f"    | {line}")

        for name, extra, expect_hits in HISTORICAL_CASES:
            result = _scan_fixture(tmp, extra, base=HISTORICAL_TREE)
            hits = result.violations + result.capacity
            ok = bool(hits) == expect_hits
            if not ok:
                failures.append(name)
            print(f"  {'PASS' if ok else 'FAIL'} {name:<26} {len(hits)} 条报出"
                  f"（期望{'有' if expect_hits else '无'}）")
            for line in hits:
                print(f"    | {line}")

    total = len(CASES) + len(HISTORICAL_CASES) + 1
    print(f"\n自验：{total - len(failures)}/{total}")
    return EXIT_OK if not failures else EXIT_FAILED


# ---------------------------------------------------------------- 入口
def _print(result: ScanResult, verbose: bool) -> None:
    if verbose:
        for edge in result.edges:
            print(f"  {edge.src:<10} → {edge.dst:<10} {edge.where}")
        print()
    print(f"{result.files} 个文件、{len(result.edges)} 条目录边")
    for line in result.violations:
        print(f"违规：{line}")
    for line in result.capacity:
        print(f"容量：{line}")
    if not result.violations and not result.capacity:
        print("依赖方向：无违规")
    if verbose:
        # 不判据，只为透明：这些头在跨层共享形状（typedef / C 结构体），不是实现依赖。
        print(f"\n头文件层的 include（不计入判据，共 {len(result.shape_edges)} 条）：")
        for edge in result.shape_edges:
            print(f"  {edge.src:<10} → {edge.dst:<10} {edge.where}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="native/facility/ 的目录依赖方向（设施 v6 设计 §3 的允许表）。")
    parser.add_argument("--list", action="store_true", help="把每一条边都打出来")
    parser.add_argument("--self-test", action="store_true",
                        help="验检查器自己：当前树必须干净，注入的每条违规必须报出来")
    args = parser.parse_args(argv)

    if args.self_test:
        return _self_test()

    try:
        result = scan(FACILITY)
    except FileNotFoundError as exc:
        print(f"跑不起来：{exc}", file=sys.stderr)
        return EXIT_UNKNOWN
    _print(result, args.list)
    return EXIT_OK if not result.violations and not result.capacity else EXIT_FAILED


if __name__ == "__main__":
    sys.exit(main())
