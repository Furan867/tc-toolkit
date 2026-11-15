#!python3
"""一眼看出每个 hook 点装没装上 —— 只读进程内存，不写、不挂调试器。

    py tools/check_hooks.py                       # 查正在跑的游戏
    py tools/check_hooks.py --pid 98364
    py tools/check_hooks.py --expect hooked sim.preorder sim.parse_state

逐点读 `prologue_len + 8` 字节，四种状态：

    HOOKED      首字节 `0xE9`（jmp rel32，我们的 detour）
    CLEAN       前 `prologue_len` 字节与点表里的序言逐字节相同（没装，也没被别人占）
    MISMATCH    两者都不是：点被别的 hook 占了 / 游戏更新了 / 地址读错了
    NO_MODULE   这个点的模块没加载（例如 `compile.dll` 不在进程里），无从判断

`--expect` 断言的点由位置参数指定（可多个）；不给就是每个点都断言。

RVA 与序言从 `native/facility/attach/points_gen.c` 解析，不在这里硬编码 —— Steam 更新会让全部
地址位移，写死的 RVA 只会给出「看着对、其实读到别处」的结果。

退出码：0 = 全部 HOOKED/CLEAN（且 `--expect` 都满足）；1 = 有 MISMATCH 或 `--expect`
不符；2 = 进程/模块找不到，或 `points_gen.c` 解析不出来。
"""
from __future__ import annotations

import argparse
import contextlib
import pathlib
import re
import sys
from dataclasses import dataclass
from typing import Any, cast

# Windows 下 stdout 走管道时默认 GBK，中文与 `--help` 会变乱码
for _stream in (sys.stdout, sys.stderr):
    with contextlib.suppress(Exception):
        cast(Any, _stream).reconfigure(encoding="utf-8", errors="replace")

EXIT_OK = 0
EXIT_FAILED = 1
EXIT_UNKNOWN = 2

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import native_paths  # noqa: E402

POINTS_GEN = native_paths.POINTS_GEN

STATE_HOOKED = "HOOKED"
STATE_CLEAN = "CLEAN"
STATE_MISMATCH = "MISMATCH"
STATE_NO_MODULE = "NO_MODULE"

# 多读几个字节：MISMATCH 时要和序言对照，且 5 字节 jmp 可能盖住更长的序言。
_TAIL_BYTES = 8


class PointsParseError(RuntimeError):
    """`points_gen.c` 的形状和本工具认识的不一样（重生成过、或格式变了）。"""


@dataclass(frozen=True)
class Point:
    alias: str
    module: str     # tc_module 枚举名，例如 "TC_MOD_EXE"
    rva: int
    prologue: bytes


def _windows_layer():
    """仓库根要先上 `sys.path` 才能 `import libs.*`。

    补 path 放在函数里而不是模块顶层：项目规范禁 `# noqa`，而顶层先写语句会把
    import 挤到语句后面（E402）。这个工具只在 Windows 上跑得起来（走
    ReadProcessMemory），导入失败直接抛给调用方。
    """
    if str(REPO_ROOT) not in sys.path:
        sys.path.insert(0, str(REPO_ROOT))
    # `import libs.x as x` 而不是 `from libs import x`：pi-lens 只按
    # `libs/__init__.py` 里有没有这个名字判子模块，后者会被报成「未知符号」。
    import libs.tc_common as tc_common
    import libs.winmem as winmem

    return tc_common, winmem


def _module_names(tc_common):
    """`tc_module` 枚举名 → 进程模块名，与 `native/facility/lifecycle/lifecycle.cc` 的 `module_base` 同表。"""
    return {
        "TC_MOD_EXE": tc_common.GAME_EXE_NAME,
        "TC_MOD_GAME_ENGINE": "game_engine.dll",
        "TC_MOD_COMPILE": tc_common.GAME_DLL_NAME,
    }


_PROLOGUE_ARRAY = re.compile(
    r"static\s+const\s+uint8_t\s+(k_prologue_\w+)\[\]\s*=\s*\{([^}]*)\}\s*;")
_POINTS_BODY = re.compile(r"const\s+tc_point\s+k_points\[\]\s*=\s*\{(.*?)\n\}\s*;", re.DOTALL)
_POINT_ENTRY = re.compile(r"\{\s*\.alias\s*=\s*\"([^\"]+)\",(.*?)\n\s*\}\s*,", re.DOTALL)
_HEX_BYTE = re.compile(r"0x([0-9A-Fa-f]{2})")
_ENTRY_MODULE = re.compile(r"\.module\s*=\s*(\w+)")
_ENTRY_RVA = re.compile(r"\.rva\s*=\s*(0x[0-9A-Fa-f]+)")
_ENTRY_PROLOGUE = re.compile(r"\.prologue\s*=\s*(k_prologue_\w+)")
_ENTRY_PROLOGUE_LEN = re.compile(r"\.prologue_len\s*=\s*(\d+)")


def parse_points(text):
    """从 `points_gen.c` 解出所有点。形状对不上就抛 `PointsParseError`。"""
    prologues = {}
    for name, body in _PROLOGUE_ARRAY.findall(text):
        prologues[name] = bytes(int(tok, 16) for tok in _HEX_BYTE.findall(body))
    if not prologues:
        raise PointsParseError("没找到序言数组（k_prologue_*）")

    table = _POINTS_BODY.search(text)
    if table is None:
        raise PointsParseError("没找到 k_points[] 定义")

    points = []
    for alias, entry in _POINT_ENTRY.findall(table.group(1)):
        module = _ENTRY_MODULE.search(entry)
        rva = _ENTRY_RVA.search(entry)
        prologue_name = _ENTRY_PROLOGUE.search(entry)
        prologue_len = _ENTRY_PROLOGUE_LEN.search(entry)
        if (module is None or rva is None
                or prologue_name is None or prologue_len is None):
            raise PointsParseError(
                f"点 {alias} 缺 .module/.rva/.prologue/.prologue_len 中的字段")
        raw = prologues.get(prologue_name.group(1))
        if raw is None:
            raise PointsParseError(f"点 {alias} 引用了不存在的序言 {prologue_name.group(1)}")
        length = int(prologue_len.group(1))
        if not 0 < length <= len(raw):
            raise PointsParseError(
                f"点 {alias} 的 prologue_len={length} 与序言数组长度 {len(raw)} 不合")
        points.append(Point(alias, module.group(1), int(rva.group(1), 16), raw[:length]))

    if not points:
        raise PointsParseError("k_points[] 是空的")
    return points


def judge(data: bytes, prologue: bytes) -> str:
    """三态判定。

    读回的字节比序言还少也归 MISMATCH：读不到那儿就说明地址不对，与「序言变了」一样
    是必须人看的情况，不能当成 CLEAN。
    """
    if data[:1] == b"\xe9":
        return STATE_HOOKED
    if len(data) >= len(prologue) and data[:len(prologue)] == prologue:
        return STATE_CLEAN
    return STATE_MISMATCH


def _hex(data: bytes) -> str:
    return " ".join(f"{byte:02x}" for byte in data) if data else "(空)"


def _parse_args(argv):
    parser = argparse.ArgumentParser(
        description="查每个 hook 点装没装上（只读进程内存）。",
        epilog=f"点表与序言从 {native_paths.POINTS_GEN.relative_to(REPO_ROOT)} 解析。")
    parser.add_argument("--pid", type=int, help="目标进程 PID（默认找正在跑的游戏）")
    parser.add_argument("--expect", choices=("hooked", "clean"),
                        help="断言这些点的状态是 hooked 还是 clean，不符退 1")
    parser.add_argument("aliases", nargs="*", metavar="ALIAS",
                        help="只断言这些点（默认全部）；alias 见输出第一列")
    return parser.parse_args(argv)


def main(argv=None) -> int:
    args = _parse_args(argv)
    tc_common, winmem = _windows_layer()

    try:
        points = parse_points(POINTS_GEN.read_text(encoding="utf-8"))
    except (OSError, PointsParseError) as exc:
        print(f"解析 {POINTS_GEN} 失败：{exc}", file=sys.stderr)
        return EXIT_UNKNOWN

    module_names = _module_names(tc_common)
    unknown = sorted({point.module for point in points} - set(module_names))
    if unknown:
        print(f"points_gen.c 里有本工具不认识的模块枚举：{', '.join(unknown)}",
              file=sys.stderr)
        return EXIT_UNKNOWN

    pid = args.pid if args.pid is not None else winmem.find_pid()
    if pid is None:
        print(f"找不到正在运行的 {tc_common.GAME_EXE_NAME}（可用 --pid 指定）",
              file=sys.stderr)
        return EXIT_UNKNOWN
    handle = winmem.open_process(pid)
    if not handle:
        print(f"打不开进程 {pid}（被保护或拒绝访问）", file=sys.stderr)
        return EXIT_UNKNOWN

    bases = {}          # 模块名 → 基址；None = 没加载
    states = {}         # alias → 状态
    print(f"pid {pid}  {POINTS_GEN.name}")
    for point in points:
        name = module_names[point.module]
        if name not in bases:
            bases[name] = winmem.find_module(pid, name)[0]
        base = bases[name]
        if base is None:
            states[point.alias] = STATE_NO_MODULE
            print(f"{point.alias:<18} {STATE_NO_MODULE:<9} 模块 {name} 未加载，跳过")
            continue

        prologue = point.prologue
        data = winmem.rpm(handle, base + point.rva, len(prologue) + _TAIL_BYTES) or b""
        state = judge(data, prologue)
        states[point.alias] = state
        print(f"{point.alias:<18} {state:<9} rva=0x{point.rva:06x}  {_hex(data)}")
        if state == STATE_MISMATCH:
            print(f"{'':<18} 期望 {_hex(prologue)}")
            print(f"{'':<18} 实际(前 {len(prologue)} 字节) {_hex(data[:len(prologue)])}，"
                  f"读回 {len(data)}/{len(prologue) + _TAIL_BYTES} 字节")

    counts = {state: sum(1 for s in states.values() if s == state)
              for state in (STATE_HOOKED, STATE_CLEAN, STATE_MISMATCH, STATE_NO_MODULE)}
    print(f"共 {len(states)} 个点：{counts[STATE_HOOKED]} HOOKED，"
          f"{counts[STATE_CLEAN]} CLEAN，{counts[STATE_MISMATCH]} MISMATCH，"
          f"{counts[STATE_NO_MODULE]} NO_MODULE")

    if counts[STATE_NO_MODULE]:
        return EXIT_UNKNOWN

    if args.expect:
        targets = args.aliases or [point.alias for point in points]
        wanted = args.expect.upper()
        wrong = [alias for alias in targets if alias not in states]
        if wrong:
            print(f"点表里没有这些点：{', '.join(wrong)}", file=sys.stderr)
            return EXIT_UNKNOWN
        unmet = [alias for alias in targets if states[alias] != wanted]
        if unmet:
            print("--expect 不符：" + "，".join(f"{alias}={states[alias]}" for alias in unmet),
                  file=sys.stderr)
            return EXIT_FAILED

    return EXIT_FAILED if counts[STATE_MISMATCH] else EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
