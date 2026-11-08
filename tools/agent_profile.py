#!python3
"""生成 / 校验 `compat/agent_profiles/<profile_id>.json`（设计 §6.1 target 表 + §9 画像）。

`profile_id` 来自 `libs/game_profile.py`（三模块的 PE 元组）；**RVA 与 prologue 一律从
当前 PE 现取** —— 表里不写死任何地址，Steam 更新后重跑一次即可：

    精确名字       EXE：`nm` 的 COFF 符号表，按 target 的符号正则匹配（必须恰好一个）
                   DLL：PE 导出目录里的同名导出（`game_engine.dll` 没有符号表）
    RVA            EXE：符号的 VA − ImageBase；DLL：导出表直接给的 RVA
    prologue       `objdump -d` 只反汇编函数开头那一小段；长度取「≥5 字节的最小指令边界」
                   （入口改写是 5 字节 rel32，trampoline 必须整条搬移指令）

每个 target 都记 `module`（RVA 相对哪个模块，agent 按它取基址）与 `symbol_source`
（`coff` / `export`）。导出型 target 没有 COFF 名，`coff_name` 存的是**导出名**；
`symbol_source` 就是为了不让它被读成「EXE 里的 COFF 符号」。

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
import struct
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
# 2：逐 target 加了 `symbol_source`、多了导出型 target（`pump`），`coff_name` 因此不一定
# 是 COFF 名。不兼容旧画像 —— 重跑生成器即可。
SCHEMA = 2
PROLOGUE_MIN = 5       # 入口改写的 rel32 跳长度
PROLOGUE_WINDOW = 32   # 找第一个 ≥5 字节边界只需看开头这一小段
GAME_ENGINE_MODULE = "game_engine.dll"   # 与 libs/game_profile.py 的画像模块同名


class ProfileToolError(RuntimeError):
    """跑不起来（缺工具 / 符号对不上），不是「画像不匹配」。"""


@dataclass(frozen=True)
class TargetSpec:
    """一个 target 的定位方式。`name` 是 `hook.install` / `call` 接受的名字（设计 §6.1）。

    `module` 是 RVA 相对的那个模块（EXE 或 `game_engine.dll`）；`coff_pattern` 与
    `export_name` 二选一 —— 有 COFF 符号表的模块走 `nm`，只有导出目录的 DLL 走导出表。
    两条路都是「从当前 PE 现取」，所以这里仍然一个地址都没有。
    """

    name: str
    module: str
    note: str             # 同名前缀有多个符号时，凭什么选这一个
    coff_pattern: str | None = None
    export_name: str | None = None
    call_allowed: bool = False  # 只有签名已核实的底层调用入口才置 true


TARGET_SPECS = (
    TargetSpec(
        name="parse_state",
        module=tc_common.GAME_EXE_NAME,
        coff_pattern=r"^parse_state__modelZsave95mongerZsave95monger(_u\d+)?$",
        note="全 exe 只有这一个 `parse_state`（存档解析），无同名歧义",
    ),
    TargetSpec(
        name="preorder",
        module=tc_common.GAME_EXE_NAME,
        # process_request 的 kind0 分支在 0x14025f4b3 调的是 preorder__...u8749，
        # 不是 compile_thread 里的 u3523，也不是 preorder 模块的 u31266 重载。
        coff_pattern=r"^preorder__modelZsimulationZpreorder_u8749$",
        note="process_request kind0 的直接目标；u3523/u31266 是别的入口/重载，"
             "不在 frontend → 电路快照这条链路",
    ),
    TargetSpec(
        name="jit",
        module=tc_common.GAME_EXE_NAME,
        coff_pattern=r"^jit__modelZsimulationZjitZjit(_u\d+)?$",
        note="与 simplexc/tools/verify_game_contract.py 的 SYM_JIT 同一条",
    ),
    TargetSpec(
        name="pump",
        module=GAME_ENGINE_MODULE,
        # ImGui::InvisibleButton：导出入口可直接改写（igEnd 是 jmp thunk，不可 hook）。
        # "每帧必调/最小化仍在调" 是 G0 实测项，这里只能保证「按名字拿到同一个函数」。
        export_name="igInvisibleButton",
        note="game_engine.dll 导出的 ImGui::InvisibleButton；pump 观察挂点候选，"
             "每帧次数/最小化行为必须 G0 实测后才当控制点用",
    ),
    TargetSpec(
        name="sim_do",
        module=tc_common.GAME_EXE_NAME,
        coff_pattern=r"^sim_do__modelZsimulationZcompile95thread(_u\d+)?$",
        note="仿真控制入口：当前构建静态分析为 (void* model, u8 command, i64 target)；"
             "只经主线程 pump 调用，不直接写 commands",
        call_allowed=True,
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


def _section_table(data: bytes) -> list[tuple[int, int, int, int]]:
    """节表 → [(VirtualAddress, VirtualSize, PointerToRawData, SizeOfRawData)]。

    可选头长度取 COFF 头里的 `SizeOfOptionalHeader`（`e_lfanew+20`），不按 magic 算：
    算错会让整张节表错位，RVA → 文件偏移跟着全错。节头里的四个字段顺序与这里不同
    （VirtualSize 在前、两个 raw 字段反着），所以不直接拿 `<IIII` 元组当结果用。
    """
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if data[e_lfanew:e_lfanew + 4] != b"PE\0\0":
        raise ProfileToolError(f"e_lfanew(0x{e_lfanew:x}) 处不是 PE 签名")
    coff = e_lfanew + 4
    count = struct.unpack_from("<H", data, coff + 2)[0]
    optional = coff + 20 + struct.unpack_from("<H", data, coff + 16)[0]
    sections: list[tuple[int, int, int, int]] = []
    for index in range(count):
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from(
            "<IIII", data, optional + index * 40 + 8)
        sections.append((vaddr, vsize, raw_ptr, raw_size))
    return sections


def _parse_exports(data: bytes, label: str) -> dict[str, int]:
    """PE 导出目录 → {导出名: RVA}。不跟转发导出（没有名字可跟）。"""
    sections = _section_table(data)
    optional_header = struct.unpack_from("<I", data, 0x3C)[0] + 24
    # 数据目录 0 号（导出表）：PE32 与 PE32+ 差在可选头的固定部分（96 / 112）。
    directory = optional_header + (
        112 if struct.unpack_from("<H", data, optional_header)[0] == 0x20B else 96)
    export_rva, _export_size = struct.unpack_from("<II", data, directory)
    if export_rva == 0:
        return {}

    def file_offset(rva: int) -> int:
        for vaddr, vsize, raw_ptr, raw_size in sections:
            if vaddr <= rva < vaddr + max(vsize, raw_size):
                return raw_ptr + (rva - vaddr)
        raise ProfileToolError(f"{label} 里 RVA 0x{rva:x} 不在任何节里")

    table = file_offset(export_rva)
    name_count, address_rva, names_rva, ordinals_rva = struct.unpack_from("<IIII", data,
                                                                          table + 24)
    names = file_offset(names_rva)
    ordinals = file_offset(ordinals_rva)
    addresses = file_offset(address_rva)

    exports: dict[str, int] = {}
    for index in range(name_count):
        name_off = file_offset(struct.unpack_from("<I", data, names + 4 * index)[0])
        name_end = data.find(b"\0", name_off)
        if name_end < 0:
            raise ProfileToolError(f"{label} 的导出名在 0x{name_off:x} 处没有结尾")
        ordinal = struct.unpack_from("<H", data, ordinals + 2 * index)[0]
        exports[data[name_off:name_end].decode("ascii")] = struct.unpack_from(
            "<I", data, addresses + 4 * ordinal)[0]
    return exports


def read_exports(dll_path: Path) -> dict[str, int]:
    """一个模块的导出表 → {导出名: RVA}。

    `game_engine.dll` 没有 COFF 符号表（`nm` 说 no symbols），导出目录是唯一能按名字
    拿到 RVA 的地方；它也是现取，表里不写地址。
    """
    try:
        data = dll_path.read_bytes()
    except OSError as exc:
        raise ProfileToolError(f"读不了 {dll_path}：{exc}") from exc
    try:
        return _parse_exports(data, dll_path.name)
    except (struct.error, ValueError) as exc:
        raise ProfileToolError(f"{dll_path} 的导出目录读不出来：{exc}") from exc


@dataclass(frozen=True)
class ModuleImage:
    """画像里一个模块的「名字 → RVA」来源。

    EXE 有 Nim 的 COFF 符号表（`nm`），`game_engine.dll` 只有导出目录。两份都放在这里，
    是因为 target 表的 `rva` 一律相对**本模块**的 image base。
    """

    path: Path
    image_base: int
    coff: dict[str, int]
    exports: dict[str, int]


def load_module_images(game_dir: Path, headers: dict[str, game_profile.PeHeader],
                       nm_path: str) -> dict[str, ModuleImage]:
    """target 表用到的模块各读一遍：要 COFF 名的走 `nm`，要导出名的读导出目录。"""
    images: dict[str, ModuleImage] = {}
    for module in sorted({spec.module for spec in TARGET_SPECS}):
        header = headers.get(module)
        if header is None:
            raise ProfileToolError(
                f"target 表里的模块 {module} 不在画像模块表里：{sorted(headers)}"
            )
        specs = [spec for spec in TARGET_SPECS if spec.module == module]
        path = game_dir / module
        images[module] = ModuleImage(
            path=path,
            image_base=header.image_base,
            coff=read_symbols(nm_path, path) if any(s.coff_pattern for s in specs) else {},
            exports=read_exports(path) if any(s.export_name for s in specs) else {},
        )
    return images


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

def resolve_target(spec: TargetSpec, image: ModuleImage, objdump_path: str) -> dict[str, Any]:
    """一个 target → 表里那一行。名字必须**恰好一个**，多了少了都报错。

    `rva` 一律相对**本模块**的 image base：agent 装 hook 时先按 `module` 取模块句柄。
    """
    candidates: list[dict[str, Any]] = []
    if spec.export_name is not None:
        if spec.export_name not in image.exports:
            raise ProfileToolError(
                f"target `{spec.name}`：{image.path.name} 的导出目录里没有 "
                f"{spec.export_name} —— 游戏更新后 target 表要重核，不猜"
            )
        symbol_name = spec.export_name
        symbol_source = "export"
        rva = image.exports[symbol_name]
        name_pattern = None
    else:
        coff_pattern = spec.coff_pattern
        if coff_pattern is None:
            raise ProfileToolError(
                f"target `{spec.name}` 没给定位方式（`coff_pattern` 或 `export_name` 二选一）"
            )
        pattern = re.compile(coff_pattern)
        matched = sorted(name for name in image.coff if pattern.match(name))
        if len(matched) != 1:
            raise ProfileToolError(
                f"target `{spec.name}` 的符号正则 {coff_pattern} 匹配到 {len(matched)} 个："
                f"{matched or '（一个也没有）'} —— 游戏更新后 target 表要重核，不猜"
            )
        symbol_name = matched[0]
        symbol_source = "coff"
        rva = image.coff[symbol_name] - image.image_base
        name_pattern = coff_pattern
        loose = re.compile(rf"^{re.escape(spec.name)}__")
        candidates = [
            {"coff_name": name, "rva": f"0x{image.coff[name] - image.image_base:x}"}
            for name in sorted(image.coff) if loose.match(name)
        ]

    target: dict[str, Any] = {
        "module": spec.module,
        "symbol_source": symbol_source,
        "coff_name": symbol_name,
        "rva": f"0x{rva:x}",
        "call_allowed": spec.call_allowed,
        "note": spec.note,
        "symbol_candidates": candidates,
    }
    if name_pattern is not None:
        target["coff_name_pattern"] = name_pattern
    target.update(analyze_prologue(objdump_path, image.path, image.image_base + rva))
    return target


def build_profile(game_dir: Path) -> dict[str, Any]:
    """整份画像（不落盘）。前端/manifest 里的 `profile_id` 就是这里算的那个。"""
    headers = game_profile.read_profile_modules(game_dir)
    objdump_path = tc_common.tool("objdump")
    images = load_module_images(game_dir, headers, tc_common.tool("nm"))

    return {
        "schema": SCHEMA,
        "profile_id": game_profile.profile_id(headers),
        "generated_by": "tools/agent_profile.py",
        "notes": "只有 sim_do 的调用契约做过静态核对；其余 target 只允许记录调用；"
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
            spec.name: resolve_target(spec, images[spec.module], objdump_path)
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
        print(f"  {name}: {target['module']}!{target['coff_name']}  rva={target['rva']}  "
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
