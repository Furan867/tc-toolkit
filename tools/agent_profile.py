#!python3
"""生成 / 校验 `compat/agent_profiles/<profile_id>.json`（设计 §6.1 target 表 + §9 画像）。

`profile_id` 来自 `libs/game_profile.py`（三模块的 PE 元组）；**RVA 与 prologue 一律从
当前 PE 现取** —— 表里不写死任何地址，Steam 更新后重跑一次即可：

    精确 COFF 名   `nm` 的符号表，按每个 target 的符号正则匹配（必须恰好一个）
    RVA            符号的 VA − PE 的 ImageBase
    prologue       `objdump -d` 只反汇编函数开头那一小段；长度取「≥5 字节的最小指令边界」
                   （入口改写是 5 字节 rel32，trampoline 必须整条搬移指令）

`hookable` 只判 prologue 的**可原样搬移性**：含 RIP 相对寻址或相对分支就搬不了
（搬到 trampoline 里地址就变了）。判不出来的一律 false，`hook_blockers` 写原因 ——
设计 §6.2 是「不满足就 `hook_unavailable`，不按能搬移硬上」。

用法
----
    python tools/agent_profile.py            # 生成 compat/agent_profiles/<id>.json
    python tools/agent_profile.py --check    # 只校验：磁盘上的画像能否原样复现

退出码
------
    0  成功（`--check` 表示磁盘上的画像与现算的逐字段相同）
    1  `--check` 不一致，或画像文件不是合法 JSON
    2  跑不起来：缺文件 / 缺 nm·objdump / 符号对不上（游戏更新后 target 表要重核）
"""
from __future__ import annotations

import argparse
import contextlib
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast

# Windows 下 stdout 走管道时默认 GBK，中文会变乱码
for _stream in (sys.stdout, sys.stderr):
    with contextlib.suppress(Exception):
        cast(Any, _stream).reconfigure(encoding="utf-8", errors="replace")

_REPO = Path(__file__).resolve().parent.parent   # tc-toolkit/
if str(_REPO) not in sys.path:
    sys.path.insert(0, str(_REPO))

# `import libs.x as x` 而不是仓库里通行的 `from libs import x`：pi-lens 只按
# `libs/__init__.py` 里有没有这个名字判子模块，后者会被报成「未知符号」。
import libs.game_profile as game_profile  # noqa: E402
import libs.tc_common as tc_common  # noqa: E402

PROFILE_DIR = _REPO / "compat" / "agent_profiles"
SCHEMA = 1
PROLOGUE_MIN = 5       # 入口改写的 rel32 跳长度
PROLOGUE_WINDOW = 32   # 找第一个 ≥5 字节边界只需看开头这一小段


class ProfileToolError(RuntimeError):
    """跑不起来（缺工具 / 符号对不上），不是「画像不匹配」。"""


@dataclass(frozen=True)
class TargetSpec:
    """一个 target 的定位方式。`name` 是 `hook.install` / `call` 接受的名字（设计 §6.1）。"""

    name: str
    module: str
    symbol_pattern: str   # `_uNNNN` 是 Nim 的唯一编号，更新后可能变，故可选
    note: str             # 同名前缀有多个符号时，凭什么选这一个


TARGET_SPECS = (
    TargetSpec(
        name="parse_state",
        module=tc_common.GAME_EXE_NAME,
        symbol_pattern=r"^parse_state__modelZsave95mongerZsave95monger(_u\d+)?$",
        note="全 exe 只有这一个 `parse_state`（存档解析），无同名歧义",
    ),
    TargetSpec(
        name="preorder",
        module=tc_common.GAME_EXE_NAME,
        # process_request 的 kind0 分支在 0x14025f4b3 调的是 preorder__...u8749，
        # 不是 compile_thread 里的 u3523，也不是 preorder 模块的 u31266 重载。
        symbol_pattern=r"^preorder__modelZsimulationZpreorder_u8749$",
        note="process_request kind0 的直接目标；u3523/u31266 是别的入口/重载，"
             "不在 frontend → 电路快照这条链路",
    ),
    TargetSpec(
        name="jit",
        module=tc_common.GAME_EXE_NAME,
        symbol_pattern=r"^jit__modelZsimulationZjitZjit(_u\d+)?$",
        note="与 simplexc/tools/verify_game_contract.py 的 SYM_JIT 同一条",
    ),
)

_NM_LINE = re.compile(r"^([0-9a-fA-F]+)\s+[Tt]\s+(\S+)$")
_OBJDUMP_ADDR = re.compile(r"^[0-9a-f]{4,16}:$")
_INSN_PREFIX = re.compile(r"^(rex[.\w]*|data16|data32|addr32|bnd|lock|notrack|rep\w*)$")


@dataclass(frozen=True)
class Instr:
    addr: int
    raw: str
    text: str


# ------------------------------------------------------------------ 符号与反汇编

def read_symbols(nm_path: str, exe_path: Path) -> dict[str, int]:
    """`nm` 的文本符号表 → {符号名: VA}。只要代码符号（`T`/`t`）。"""
    try:
        proc = subprocess.run([nm_path, str(exe_path)], capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
    except OSError as exc:
        raise ProfileToolError(f"跑不了 {nm_path}：{exc}") from exc
    if proc.returncode != 0:
        raise ProfileToolError(f"nm 退出码 {proc.returncode}：{proc.stderr.strip()[:200]}")

    symbols: dict[str, int] = {}
    for line in proc.stdout.splitlines():
        match = _NM_LINE.match(line.strip())
        if match:
            symbols[match.group(2)] = int(match.group(1), 16)
    if not symbols:
        raise ProfileToolError(f"{exe_path} 没有符号表 —— 拿不到精确 COFF 名，画像做不出来")
    return symbols


def disassemble(objdump_path: str, exe_path: Path, start: int, end: int) -> list[Instr]:
    """只反汇编 `[start, end)`（不整段反汇编 9 MB 的 .text）。

    objdump 对长指令会把字节折到下一行（地址列空、只剩字节）；那行并回上一条，
    否则指令长度会算短、prologue 边界跟着错。
    """
    cmd = [objdump_path, "-d", f"--start-address=0x{start:x}",
           f"--stop-address=0x{end:x}", str(exe_path)]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              encoding="utf-8", errors="replace")
    except OSError as exc:
        raise ProfileToolError(f"跑不了 {objdump_path}：{exc}") from exc
    if proc.returncode != 0:
        raise ProfileToolError(f"objdump 退出码 {proc.returncode}：{proc.stderr.strip()[:200]}")

    out: list[Instr] = []
    for line in proc.stdout.splitlines():
        parts = line.split("\t")
        if len(parts) < 2:
            continue
        head = parts[0].strip()
        if not _OBJDUMP_ADDR.match(head):
            continue
        raw = parts[1].strip()
        if not raw or any(len(token) != 2 for token in raw.split()):
            continue
        text = parts[2].strip() if len(parts) > 2 else ""
        if not text:
            if out:
                out[-1] = Instr(out[-1].addr, f"{out[-1].raw} {raw}", out[-1].text)
            continue
        out.append(Instr(int(head[:-1], 16), raw, text))
    return out


def _mnemonic_operand(text: str) -> tuple[str, str]:
    """AT&T 文本 → (助记符, 操作数)。跳过 `rex.W` / `data16` 这类前缀 token。"""
    tokens = text.split()
    index = 0
    while index + 1 < len(tokens) and _INSN_PREFIX.match(tokens[index]):
        index += 1
    if index >= len(tokens):
        return "", ""
    return tokens[index], " ".join(tokens[index + 1:])


def _is_relative_branch(mnemonic: str, operand: str) -> bool:
    """`j*` / `loop*` / `call` 的直接形式；`*` 开头是间接，不算相对分支。"""
    if mnemonic != "call" and not mnemonic.startswith(("j", "loop")):
        return False
    return not operand.lstrip().startswith("*")


def analyze_prologue(objdump_path: str, exe_path: Path, va: int) -> dict[str, Any]:
    """函数入口前几条指令 → prologue_len / prologue_hex / hookable / hook_blockers。"""
    instrs = disassemble(objdump_path, exe_path, va, va + PROLOGUE_WINDOW)
    if not instrs or instrs[0].addr != va:
        return {
            "prologue_len": 0,
            "prologue_hex": "",
            "hookable": False,
            "hook_blockers": [f"objdump 没有从 0x{va:X} 吐出指令 —— 地址不在 .text 里？"],
        }

    blockers: list[str] = []
    prologue: list[Instr] = []
    length = 0
    for instr in instrs:
        if instr.addr != va + length:
            blockers.append(f"+0x{length:x} 处指令边界断开（下一条在 0x{instr.addr:X}）")
            break
        mnemonic, operand = _mnemonic_operand(instr.text)
        if "(%rip)" in instr.text:
            blockers.append(f"+0x{instr.addr - va:x} RIP 相对寻址：{instr.text}")
        elif _is_relative_branch(mnemonic, operand):
            blockers.append(f"+0x{instr.addr - va:x} 相对分支：{instr.text}")
        prologue.append(instr)
        length += len(instr.raw.split())
        if length >= PROLOGUE_MIN:
            break
    if length < PROLOGUE_MIN and not blockers:
        blockers.append(f"前 {PROLOGUE_WINDOW} 字节内没有 ≥{PROLOGUE_MIN} 字节的指令边界")

    return {
        "prologue_len": length,
        "prologue_hex": "".join(byte for instr in prologue for byte in instr.raw.split()),
        "hookable": not blockers,
        "hook_blockers": blockers,
    }


# ------------------------------------------------------------------------ 画像

def resolve_target(spec: TargetSpec, symbols: dict[str, int], image_base: int,
                   objdump_path: str, exe_path: Path) -> dict[str, Any]:
    """一个 target → 表里那一行。符号匹配必须**恰好一个**，多了少了都报错。"""
    pattern = re.compile(spec.symbol_pattern)
    matched = sorted(name for name in symbols if pattern.match(name))
    if len(matched) != 1:
        raise ProfileToolError(
            f"target `{spec.name}` 的符号正则 {spec.symbol_pattern} 匹配到 {len(matched)} 个："
            f"{matched or '（一个也没有）'} —— 游戏更新后 target 表要重核，不猜"
        )

    coff_name = matched[0]
    loose = re.compile(rf"^{re.escape(spec.name)}__")
    candidates = [
        {"coff_name": name, "rva": f"0x{symbols[name] - image_base:x}"}
        for name in sorted(symbols) if loose.match(name)
    ]
    target: dict[str, Any] = {
        "module": spec.module,
        "coff_name": coff_name,
        "coff_name_pattern": spec.symbol_pattern,
        "rva": f"0x{symbols[coff_name] - image_base:x}",
        "call_allowed": False,      # 签名未核实（设计 §13 Q3）：只允许记录调用
        "note": spec.note,
        "symbol_candidates": candidates,
    }
    target.update(analyze_prologue(objdump_path, exe_path, symbols[coff_name]))
    return target


def build_profile(game_dir: Path) -> dict[str, Any]:
    """整份画像（不落盘）。前端/manifest 里的 `profile_id` 就是这里算的那个。"""
    headers = game_profile.read_profile_modules(game_dir)
    exe_path = game_dir / tc_common.GAME_EXE_NAME
    image_base = headers[tc_common.GAME_EXE_NAME].image_base
    nm_path = tc_common.tool("nm")
    objdump_path = tc_common.tool("objdump")
    symbols = read_symbols(nm_path, exe_path)

    return {
        "schema": SCHEMA,
        "profile_id": game_profile.profile_id(headers),
        "generated_by": "tools/agent_profile.py",
        "notes": "签名未核实（设计 §13 Q3）：call_allowed 一律 false，只允许记录调用；"
                 "RVA 只对 profile_id 这一次构建成立，不回落",
        "modules": {
            name: {
                "size_of_image": header.size_of_image,
                "time_date_stamp": header.time_date_stamp,
                "checksum": header.checksum,
            }
            for name, header in sorted(headers.items())
        },
        "targets": {
            spec.name: resolve_target(spec, symbols, image_base, objdump_path, exe_path)
            for spec in TARGET_SPECS
        },
    }


def _diff(want: Any, have: Any, path: str = "") -> list[str]:
    """画像逐字段比：只报出不同的那几处，不把两份 JSON 都倒出来。"""
    if isinstance(want, dict) and isinstance(have, dict):
        lines: list[str] = []
        for key in sorted(set(want) | set(have)):
            sub = f"{path}.{key}" if path else key
            if key not in have:
                lines.append(f"{sub}: 磁盘上缺这个字段")
            elif key not in want:
                lines.append(f"{sub}: 磁盘上多出这个字段")
            else:
                lines.extend(_diff(want[key], have[key], sub))
        return lines
    if want != have:
        return [f"{path}: 磁盘 {have!r} != 现算 {want!r}"]
    return []


def describe(profile: dict[str, Any]) -> None:
    print(f"profile_id  {profile['profile_id']}")
    for name, meta in profile["modules"].items():
        print(f"  {name}: SizeOfImage=0x{meta['size_of_image']:x} "
              f"TimeDateStamp=0x{meta['time_date_stamp']:x} CheckSum=0x{meta['checksum']:x}")
    for name, target in profile["targets"].items():
        verdict = "hookable" if target["hookable"] else "NOT hookable"
        print(f"  {name}: {target['coff_name']}  rva={target['rva']}  "
              f"prologue_len={target['prologue_len']}  {verdict}")
        for blocker in target["hook_blockers"]:
            print(f"      {blocker}")


def write_profile(profile: dict[str, Any]) -> Path:
    path = PROFILE_DIR / f"{profile['profile_id']}.json"
    text = json.dumps(profile, indent=2, ensure_ascii=False) + "\n"
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    except OSError as exc:
        raise ProfileToolError(f"写不了 {path}：{exc}") from exc
    return path


def check_profile(profile: dict[str, Any]) -> int:
    """磁盘上的画像能否被原样复现：同一个 `profile_id` + 逐字段相同。"""
    try:
        files = sorted(PROFILE_DIR.glob("*.json"))
    except OSError as exc:
        raise ProfileToolError(f"列不了 {PROFILE_DIR}：{exc}") from exc
    if not files:
        raise ProfileToolError(f"{PROFILE_DIR} 下没有画像文件 —— 先跑 python tools/agent_profile.py")

    wanted = PROFILE_DIR / f"{profile['profile_id']}.json"
    stale = [path.name for path in files if path != wanted]
    if not wanted.is_file():
        print(f"当前构建的 profile_id {profile['profile_id']} 没有对应画像", file=sys.stderr)
        print(f"{PROFILE_DIR} 下现有：{stale}", file=sys.stderr)
        return 1

    try:
        loaded = json.loads(wanted.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"{wanted} 读不动或不是合法 JSON：{exc}", file=sys.stderr)
        return 1

    diffs = _diff(profile, loaded)
    if diffs:
        print(f"{wanted.name} 与现算的画像不一致（{len(diffs)} 处）：", file=sys.stderr)
        for line in diffs:
            print(f"  {line}", file=sys.stderr)
        return 1

    print(f"{wanted.name} 可复现：profile_id 与全部字段一致")
    if stale:
        print(f"  同目录还留着别的构建的画像（本次不管）：{stale}")
    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="生成/校验游戏 agent 画像（compat/agent_profiles/）")
    parser.add_argument("--check", action="store_true",
                        help="只校验磁盘上的画像能否原样复现；不一致退出 1")
    args = parser.parse_args(argv)

    try:
        game_dir = tc_common.game_dir()
        print(f"游戏目录：{game_dir}")
        profile = build_profile(game_dir)
        describe(profile)
        if args.check:
            return check_profile(profile)
        path = write_profile(profile)
    except (game_profile.ProfileError, ProfileToolError, RuntimeError) as exc:
        print(f"画像做不出来：{exc}", file=sys.stderr)
        return 2

    print(f"写入 {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
