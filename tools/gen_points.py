#!python3
"""把三类数据合成两个 C 文件：`native/facility/attach/points_gen.c`、`thunks_gen.c`。

三类数据，三种来源（设计 §4）—— 混起来就会写出「自动猜出来的签名」：

    别名 ↔ 定位   `tools/signatures.py` 的 `symbol`（EXE 的 COFF 名正则）/ `export`（DLL 导出名）
                  → `data/symbols/exe_nm.txt` 的 `T`/`t` 行
    函数边界      `data/function_bounds.tsv`：既校验「这个 VA 真是函数起点」，也给出函数上界
    序言字节      `objdump -d` 只反汇编函数开头那一小段（复用
                  `tools/agent_profile.py: analyze_prologue`），取**≥5 字节的最小指令边界**
    签名          `tools/signatures.py`（手写，必须人工核实；`nm`/`objdump` 没有类型信息）

**序言长度选的是哪条路**（任务留了两个选项）：按 objdump 的指令边界取，不是固定 16 字节。
理由：入口改写只买 5 字节 rel32，但 trampoline 要**整条**搬移指令 —— 固定 16 字节会从指令
中间切断，搬到 trampoline 里执行的就是错的。长度上限 `PROLOGUE_MAX=16`：超过说明前几条
指令里有超长指令，得人工看一眼，**不截断**。口径与 `tools/agent_profile.py` 逐字节相同，
所以点表里的 prologue 与画像里的对得上。DLL 的点没有 `function_bounds.tsv` 可用，
只跳过边界校验（RVA 来自导出表，序言照样按指令边界取）。

thunk 的形状照 `native/facility/attach/thunk_abi.h`：**纯 C，零汇编**。hook 的 jmp 进入 thunk 时栈上
就是「被 call」的布局（[rsp] 返回地址、调用者的 32 字节 shadow、第 5 参起在 [rsp+0x28]），
普通 C 函数的序言正好对得上，所以参数类型写对就够了。每个点一份函数（point_index 是
per-point 常量，同签名也不共用），窄形参按 width 选（INT/1 → `unsigned char`），否则高位
垃圾会被当成值。带浮点/按值结构体/变参的签名在这里直接报错，不生成半对不对的 thunk。

用法
----
    python tools/gen_points.py --check   # 打印点表 + 校验磁盘生成物未漂，不写文件
    python tools/gen_points.py           # 写两个 .c

退出码
------
    0  成功（`--check` 时含义是「磁盘生成物未漂」）
    1  数据对不上（签名缺失 / 符号匹配不上 / 边界不符），或 `--check` 查出生成物漂了
    2  跑不起来（缺游戏文件 / 缺 objdump / 符号表读不出来）
"""
from __future__ import annotations

import argparse
import contextlib
import datetime
import hashlib
import re
import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast

# Windows 下 stdout 走管道时默认 GBK，中文会变乱码
for _stream in (sys.stdout, sys.stderr):
    with contextlib.suppress(Exception):
        cast(Any, _stream).reconfigure(encoding="utf-8", errors="replace")

_REPO = Path(__file__).resolve().parent.parent   # tc-toolkit/
_TOOLS = Path(__file__).resolve().parent
for _path in (_TOOLS, _REPO):
    if str(_path) not in sys.path:
        sys.path.insert(0, str(_path))

# sys.path 上面才补上，所以这几个 import 只能放这儿
import agent_profile  # noqa: E402
import native_paths  # noqa: E402
import signatures  # noqa: E402

import libs.game_profile as game_profile  # noqa: E402
import libs.tc_common as tc_common  # noqa: E402

TOOL_VERSION = 1
SYMBOLS_DUMP = _REPO / "data" / "symbols" / "exe_nm.txt"
BOUNDS_DUMP = _REPO / "data" / "function_bounds.tsv"
POINTS_OUT = native_paths.POINTS_GEN
THUNKS_OUT = native_paths.THUNKS_GEN

# 生成物的 include 拼写：带组名（`-Ifacility`）。同目录的裸名也能编，但带组名才看得出这条
# include 没跨层 —— 生成物在 attach/ 里，它 include 的是同一组的头。
ATTACH_POINTS_INCLUDE = '#include "attach/points.h"'
ATTACH_THUNK_ABI_INCLUDE = '#include "attach/thunk_abi.h"'

PROLOGUE_MIN = 5    # 入口改写是 5 字节 rel32；trampoline 至少要搬这么多才遮得住跳转
PROLOGUE_MAX = 16   # 再长就不是「开头几条小指令」了，人工看一眼
MAX_ARGS = 16       # tc_capacity.h 的 TC_MAX_ARGS：超了 tc_sig.kind/width 装不下

# 形参类型按 (kind, width) 定：契约要求窄类型必须用窄形参（INT/1 用 unsigned char），
# 用 int64_t 接一个 int 会把实参高 32 位的垃圾当成值 —— MSVC 不保证那道零扩展。
C_PARAM_TYPES = {
    (signatures.TC_PTR, 8): "void*",
    (signatures.TC_INT, 1): "unsigned char",
    (signatures.TC_INT, 4): "int",
    (signatures.TC_INT, 8): "int64_t",
}
C_RETURN_TYPES = {**C_PARAM_TYPES, (signatures.TC_VOID, 0): "void"}
SUPPORTED_HINT = "thunk 只支持 PTR、INT/1、INT/4、INT/8；浮点/按值结构体/变参要改 ABI 合同"

# attach/points.h 的 tc_module 常量名；签名表里用数字（与头文件同值），生成 C 时才换成名字
C_MODULES = {
    signatures.MODULE_EXE: "TC_MOD_EXE",
    signatures.MODULE_GAME_ENGINE: "TC_MOD_GAME_ENGINE",
    signatures.MODULE_COMPILE: "TC_MOD_COMPILE",
}

# attach/points.h 的 tc_point_kind 常量名，同上
C_POINT_KINDS = {
    signatures.POINT_USER: "TC_POINT_USER",
    signatures.POINT_FRAME: "TC_POINT_FRAME",
}

# attach/points.h 的 tc_pe_id 字段顺序：image_size / timestamp / checksum（与这里的 tuple 一致）。
PE32_PLUS_MAGIC = 0x20B

_NM_LINE = re.compile(r"^([0-9a-fA-F]+)\s+[Tt]\s+(\S+)$")
_BOUNDS_BASE = re.compile(r"^#\s*image base:\s*0x([0-9a-fA-F]+)")
_IDENT_BAD = re.compile(r"[^0-9a-zA-Z_]")


class TableError(RuntimeError):
    """数据对不上（签名缺失 / 符号匹配不上 / 边界不符）—— 不是「跑不起来」。"""


# ------------------------------------------------------------------ 输入数据

def read_nm_symbols(path: Path) -> dict[str, int]:
    """`nm` 的文本符号表 → {符号名: VA}。只认代码符号（`T`/`t`）。"""
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise TableError(f"读不了 {path}：{exc}") from exc
    symbols: dict[str, int] = {}
    for line in text.splitlines():
        match = _NM_LINE.match(line.strip())
        if match:
            symbols[match.group(2)] = int(match.group(1), 16)
    if not symbols:
        raise TableError(f"{path} 里没有 `T` 行 —— 符号表是空的？"
                         f"重取：nm \"<游戏 exe>\" > {path}")
    return symbols


def read_bounds(path: Path) -> tuple[int, dict[int, int]]:
    """`function_bounds.tsv` → (image base, {函数起点 VA: 终点 VA})。

    image base 用来和当前 PE 的头比对：两个文件出自同一次 dump，对不上就是有人只换了一半，
    那时 RVA 全错但每个点看起来都「能解析」。
    """
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise TableError(f"读不了 {path}：{exc}") from exc
    image_base: int | None = None
    bounds: dict[int, int] = {}
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.startswith("#"):
            match = _BOUNDS_BASE.match(stripped)
            if match:
                image_base = int(match.group(1), 16)
            continue
        fields = stripped.split("\t")
        if len(fields) < 2:
            raise TableError(f"{path} 有一行不是 start/end/size/name：{stripped[:80]}")
        bounds[int(fields[0], 16)] = int(fields[1], 16)
    if image_base is None:
        raise TableError(f"{path} 头部没有 `# image base: 0x...` 行 —— 拿不到 RVA 基准")
    if not bounds:
        raise TableError(f"{path} 里一个函数边界都没有")
    return image_base, bounds


# ------------------------------------------------------------------ 签名

@dataclass(frozen=True)
class Signature:
    """一个 thunk 需要知道的全部：多少参数、每个槽怎么取、返回值写多宽。"""

    args: tuple[int, ...]
    ret: int
    widths: tuple[int, ...]
    ret_width: int

    @property
    def argc(self) -> int:
        return len(self.args)

    @property
    def label(self) -> str:
        """可读且唯一的签名名（C 标识符）：`1p_2i4_1p_void`。

        按 (kind, width) 做游程编码：`2i4` = 两个 4 字节 int。int 带宽度是因为 4 字节和
        8 字节的 int 参数在 `tc_sig.width` 里是两回事；ptr 恒 8，不重复写。
        """
        units: list[str] = []
        pairs = list(zip(self.args, self.widths, strict=True))
        index = 0
        while index < len(pairs):
            kind, width = pairs[index]
            run = 1
            while index + run < len(pairs) and pairs[index + run] == (kind, width):
                run += 1
            units.append(f"{run}p" if kind == signatures.TC_PTR else f"{run}i{width}")
            index += run
        head = "_".join(units) if units else "0args"
        if self.ret == signatures.TC_VOID:
            tail = "void"
        elif self.ret == signatures.TC_PTR:
            tail = "p"
        else:
            tail = f"i{self.ret_width}"
        return f"{head}_{tail}"

    @property
    def digest(self) -> str:
        """签名摘要：`--check` 里打印，肉眼比两行是不是同一个 thunk 用。"""
        canonical = (
            f"args={','.join(str(kind) for kind in self.args)};"
            f"widths={','.join(str(width) for width in self.widths)};"
            f"ret={self.ret};ret_width={self.ret_width}"
        )
        return hashlib.sha256(canonical.encode("ascii")).hexdigest()[:8]

    @property
    def default_copy_bytes(self) -> int:
        return 8 * self.argc


def _default_width(kind: int) -> int:
    return 8 if kind == signatures.TC_PTR else 4


def signature_of(alias: str, entry: dict) -> Signature | None:
    """`signatures.py` 的一条 → Signature；带 `todo` 的条目返回 None（不进点表）。

    缺字段又不带 `todo` 是**错误**：那是表写漏了，不是「还没核实」。两者必须分开，
    否则「签名缺失」会在第一次跑时就悄悄变成一个被跳过的点。
    """
    if entry.get("todo"):
        return None

    missing = [key for key in ("args", "ret") if entry.get(key) is None]
    if missing:
        raise TableError(
            f"别名 `{alias}` 缺 {'/'.join(missing)}：tools/signatures.py 里这一条没填完，"
            f"又不带 `todo` —— 签名缺失时生成器不产出半张表"
        )
    args = tuple(entry["args"])
    if len(args) > MAX_ARGS:
        raise TableError(
            f"别名 `{alias}` 有 {len(args)} 个参数，超过 tc_capacity.h 的 TC_MAX_ARGS={MAX_ARGS}"
        )
    for kind in args:
        if kind not in (signatures.TC_INT, signatures.TC_PTR):
            raise TableError(f"别名 `{alias}` 的 args 里有不是 tc_kind 的值 {kind!r}")
    if entry["ret"] not in (signatures.TC_VOID, signatures.TC_INT, signatures.TC_PTR):
        raise TableError(f"别名 `{alias}` 的 ret 是 {entry['ret']!r}，不是 tc_kind / TC_VOID")

    widths = tuple(entry.get("widths") or [_default_width(kind) for kind in args])
    if len(widths) != len(args):
        raise TableError(
            f"别名 `{alias}` 的 widths 有 {len(widths)} 项，args 有 {len(args)} 个"
        )
    ret = int(entry["ret"])
    ret_width = int(entry.get("ret_width") or _default_width(ret))
    if ret == signatures.TC_VOID:
        ret_width = 0
    for index, (kind, width) in enumerate(zip(args, widths, strict=True)):
        if (kind, width) not in C_PARAM_TYPES:
            raise TableError(
                f"别名 `{alias}` 的第 {index + 1} 个参数是 kind={kind}/width={width}："
                f"{SUPPORTED_HINT}"
            )
    if (ret, ret_width) not in C_RETURN_TYPES:
        raise TableError(
            f"别名 `{alias}` 的返回值是 kind={ret}/width={ret_width}：{SUPPORTED_HINT}"
        )
    return Signature(args=args, ret=ret, widths=widths, ret_width=ret_width)


def point_kind_of(alias: str, entry: dict) -> int:
    """一条 → tc_point_kind。缺省 USER；写错就是表写错，不静默当成 USER。"""
    kind = entry.get("kind", signatures.POINT_USER)
    if kind not in C_POINT_KINDS:
        raise TableError(
            f"别名 `{alias}` 的 kind 是 {kind!r}，不是 attach/points.h 的 TC_POINT_USER / TC_POINT_FRAME"
        )
    return int(kind)


def locator_of(alias: str, entry: dict) -> tuple[str, str]:
    """一条 → (`symbol`|`export`, 值)。EXE 走 COFF 名，DLL 走导出名，二选一。"""
    has_symbol = entry.get("symbol") is not None
    has_export = entry.get("export") is not None
    if has_symbol == has_export:
        raise TableError(
            f"别名 `{alias}` 的定位不明确：`symbol` 与 `export` 必须恰好给一个"
            f"（现在 symbol={entry.get('symbol')!r} export={entry.get('export')!r}）"
        )
    return ("symbol", entry["symbol"]) if has_symbol else ("export", entry["export"])


def check_required_aliases() -> None:
    """没有它，删掉一条别名照样 exit 0：点只是不在了，而且签名表里再没有第二处记着它该在。

    反向只提示不算错：新增点还没核实签名时，先让它进表是允许的。
    """
    missing = [alias for alias in signatures.REQUIRED_ALIASES
               if alias not in signatures.SIGNATURES]
    if missing:
        listed = "、".join(f"`{alias}`" for alias in missing)
        raise TableError(
            f"别名 {listed} 不在 tools/signatures.py 的 SIGNATURES 里：那个点会从点表里消失，"
            f"而其余环节都只看签名表 —— 要真删，就连 REQUIRED_ALIASES 一起删并写明理由"
        )
    extra = sorted(alias for alias in signatures.SIGNATURES
                   if alias not in signatures.REQUIRED_ALIASES)
    if extra:
        listed = "、".join(f"`{alias}`" for alias in extra)
        print(f"提示：别名 {listed} 在 SIGNATURES 里但不在 REQUIRED_ALIASES 里 —— "
              f"新增点是合法的；核实签名后补进 REQUIRED_ALIASES，否则它哪天消失也没人喊",
              file=sys.stderr)


# ------------------------------------------------------------------ 一个点

@dataclass(frozen=True)
class Point:
    alias: str
    module: int
    module_label: str
    kind: int
    rva: int
    prologue: bytes
    copy_bytes: int
    signature: Signature
    hookable: bool
    blockers: tuple[str, ...]

    @property
    def symbol_name(self) -> str:
        """C 标识符里的那个别名：`sim.parse_state` → `sim_parse_state`。"""
        return _IDENT_BAD.sub("_", self.alias)


@dataclass(frozen=True)
class Table:
    points: list[Point]
    pending: list[tuple[str, str]]
    build_id: int
    build_id_text: str
    pe_id: tuple[int, int, int]   # (SizeOfImage, TimeDateStamp, CheckSum)，顺序同 tc_pe_id
    stamp: str


def module_path(module: int, game_dir: Path) -> Path:
    if module == signatures.MODULE_EXE:
        return tc_common.game_exe()
    if module == signatures.MODULE_GAME_ENGINE:
        return game_dir / "game_engine.dll"
    if module == signatures.MODULE_COMPILE:
        return tc_common.game_dll()
    raise TableError(f"不认识的模块号 {module}（attach/points.h 的 tc_module 只有 1/2/3）")


def _analyse_prologue(path: Path, va: int) -> dict[str, Any]:
    return agent_profile.analyze_prologue(tc_common.tool("objdump"), path, va)


def resolve_point(alias: str, entry: dict, sig: Signature, game_dir: Path,
                  symbols: dict[str, int], bounds_image_base: int,
                  bounds: dict[int, int], exe_header: game_profile.PeHeader) -> Point:
    module = int(entry["module"])
    module_label = signatures.MODULE_LABELS[module]
    path = module_path(module, game_dir)
    header = exe_header if module == signatures.MODULE_EXE else game_profile.read_pe_header(path)
    kind, value = locator_of(alias, entry)

    if kind == "symbol":
        if module != signatures.MODULE_EXE:
            raise TableError(
                f"别名 `{alias}` 用 `symbol` 定位但模块是 {module_label}："
                f"data/symbols/ 下只有 EXE 的 nm 导出，别的模块要么给 `export`，"
                f"要么先补一份该模块的符号 dump"
            )
        if bounds_image_base != header.image_base:
            raise TableError(
                f"data/function_bounds.tsv 的 image base 0x{bounds_image_base:x} 与当前 EXE 的 "
                f"0x{header.image_base:x} 不同：两份 dump 不是同一次取的，RVA 全错"
            )
        pattern = re.compile(value)
        matched = sorted(name for name in symbols if pattern.match(name))
        if len(matched) != 1:
            raise TableError(
                f"别名 `{alias}` 的符号正则 {value} 命中 {len(matched)} 个："
                f"{matched or '（一个也没有）'} —— 游戏更新后 signatures.py 要重核，不模糊匹配"
            )
        va = symbols[matched[0]]
        if va not in bounds:
            raise TableError(
                f"别名 `{alias}` 的符号 {matched[0]} 在 0x{va:x}，但 function_bounds.tsv 里"
                f"那一处不是函数起点 —— 两份 dump 对不上，重取"
            )
        rva = va - header.image_base
        function_end = bounds[va]
    else:
        exports = agent_profile.read_exports(path)
        if value not in exports:
            raise TableError(
                f"别名 `{alias}`：{path.name} 的导出目录里没有 {value} —— 不猜别的位置"
            )
        rva = exports[value]
        va = header.image_base + rva
        function_end = None

    if not path.is_file():
        raise RuntimeError(f"找不到 {path} —— 游戏没装全，或 TC_GAME_DIR 指错了")

    prologue = _analyse_prologue(path, va)
    length = int(prologue["prologue_len"])
    if length < PROLOGUE_MIN:
        raise TableError(
            f"别名 `{alias}`（{module_label} 0x{rva:x}）取不到 ≥{PROLOGUE_MIN} 字节的指令边界："
            f"{'；'.join(prologue['hook_blockers']) or '序言为空'}"
        )
    if length > PROLOGUE_MAX:
        raise TableError(
            f"别名 `{alias}`（{module_label} 0x{rva:x}）的序言长 {length} 字节，"
            f"超过 {PROLOGUE_MAX}：前几条指令不进常，人工看一眼"
        )
    if function_end is not None and va + length > function_end:
        raise TableError(
            f"别名 `{alias}` 的序言（{length} 字节）越过函数上界 0x{function_end:x}"
        )

    # 手写值只表示「想留多少现场」。超过参数块本身没有意义，点表里不留无意义的数——
    # 否则 capture 每条记录都按 min(copy_bytes, 8*argc) clamp 并标 truncated。
    copy_bytes = min(int(entry.get("copy_bytes") or sig.default_copy_bytes), 8 * sig.argc)
    return Point(
        alias=alias,
        module=module,
        module_label=module_label,
        kind=point_kind_of(alias, entry),
        rva=rva,
        prologue=bytes.fromhex(prologue["prologue_hex"]),
        copy_bytes=copy_bytes,
        signature=sig,
        hookable=bool(prologue["hookable"]),
        blockers=tuple(prologue["hook_blockers"]),
    )


def _assert_pe32_plus(path: Path) -> None:
    """确认 optional 头是 PE32+。

    `SizeOfImage`/`CheckSum` 在 PE32 与 PE32+ 里同偏移，但设施侧从内存映射读时按 PE32+ 写死；
    两边形状不一致就是「生成时读对了、进程内读错」，所以在这里就拦住，不往下猜。
    """
    with path.open("rb") as handle:
        head = handle.read(0x200)
    if len(head) < 0x40 or head[:2] != b"MZ":
        raise TableError(f"{path} 不是 PE（缺 MZ 头）")
    e_lfanew = struct.unpack_from("<I", head, 0x3C)[0]
    opt = e_lfanew + 4 + 20  # PE 签名(4) → COFF(20) → optional 头
    if opt + 2 > len(head):
        raise TableError(f"{path}: e_lfanew(0x{e_lfanew:x}) 越过头 0x200，读不到 optional 头")
    magic = struct.unpack_from("<H", head, opt)[0]
    if magic != PE32_PLUS_MAGIC:
        raise TableError(
            f"{path} 的 optional 头 magic 是 0x{magic:x}，不是 PE32+ 的 0x{PE32_PLUS_MAGIC:x}："
            f"设施侧按 PE32+ 偏移读内存映射，两边对不上"
        )


def build_table(game_dir: Path) -> Table:
    check_required_aliases()   # 纯数据校验，先做：签名表本身对不上的话，后面的游戏文件都不用碰
    certificate = tc_common.game_exe()
    if not certificate.is_file():
        raise RuntimeError(f"找不到 {certificate} —— 点表的 RVA 只能从当前 PE 现取")
    _assert_pe32_plus(certificate)
    exe_header = game_profile.read_pe_header(certificate)
    bounds_image_base, bounds = read_bounds(BOUNDS_DUMP)
    symbols = read_nm_symbols(SYMBOLS_DUMP)

    points: list[Point] = []
    pending: list[tuple[str, str]] = []
    for alias in sorted(signatures.SIGNATURES):
        entry = signatures.SIGNATURES[alias]
        sig = signature_of(alias, entry)
        if sig is None:
            pending.append((alias, str(entry["todo"])))
            continue
        points.append(resolve_point(alias, entry, sig, game_dir, symbols,
                                    bounds_image_base, bounds, exe_header))
    if not points:
        raise TableError("一个点也没解析出来（signatures.py 里全带 todo？）—— 不产出空表")

    build_id_text = tc_common.game_build_id() or "0"
    build_id = int(build_id_text) if build_id_text.isdigit() else 0
    pe_id = (exe_header.size_of_image, exe_header.time_date_stamp, exe_header.checksum)
    stamp = (
        f"tools/gen_points.py v{TOOL_VERSION} | "
        f"{datetime.datetime.now(datetime.UTC).strftime('%Y-%m-%dT%H:%M:%SZ')} | "
        f"exe pe=0x{pe_id[0]:x}/0x{pe_id[1]:x}/0x{pe_id[2]:x} | game_build_id={build_id_text}"
    )
    return Table(points=points, pending=pending, build_id=build_id,
                 build_id_text=build_id_text, pe_id=pe_id, stamp=stamp)


# ------------------------------------------------------------------ 生成 points_gen.c

def _prologue_array(point: Point) -> str:
    byte_list = ", ".join(f"0x{byte:02x}" for byte in point.prologue)
    return (f"static const uint8_t k_prologue_{point.symbol_name}[] = {{ {byte_list} }};")


def _sig_initialiser(sig: Signature) -> str:
    """`tc_sig` 的 kind/width 是定长数组：写满 TC_MAX_ARGS 项（定义在 tc_capacity.h），免得留半条靠零初始化。"""
    kinds = ", ".join(str(kind) for kind in sig.args + (0,) * (MAX_ARGS - sig.argc))
    widths = ", ".join(str(width) for width in sig.widths + (0,) * (MAX_ARGS - sig.argc))
    return (
        f"    .argc = {sig.argc},\n"
        f"    .ret = {sig.ret},\n"
        f"    .ret_width = {sig.ret_width},\n"
        f"    .kind = {{ {kinds} }},\n"
        f"    .width = {{ {widths} }},"
    )


def render_points(table: Table) -> str:
    sigs: dict[str, Signature] = {}
    for point in table.points:
        sigs.setdefault(point.signature.label, point.signature)

    out: list[str] = [
        "/* 生成物：不要手改。改 tools/signatures.py 后重跑 tools/gen_points.py。",
        " *",
        f" * {table.stamp}",
        f" * 点 {len(table.points)} 个，唯一签名 {len(sigs)} 个",
        " *",
        " * k_points.thunk 是函数指针转成 void*（attach/points.h 里那个字段本来就是 void*）——",
        " * ISO C 不认这条转换，只有 -Wpedantic 会报；不是类型写错，别改。",
        " */",
        "#include <stdint.h>",
        "",
        ATTACH_POINTS_INCLUDE,
        "",
        "/* 序言字节。长度见 k_points 的 prologue_len。 */",
    ]
    out.extend(_prologue_array(point) for point in table.points)
    out.extend(["", "/* 签名。kind/width 按 TC_MAX_ARGS 写满，没用到的槽是 0。 */"])
    for label, sig in sigs.items():
        out.append(f"static const tc_sig k_sig_{label} = {{")
        out.append(_sig_initialiser(sig))
        out.append("};")
    out.append("")
    out.append("/* thunk 入口：定义在 thunks_gen.c（C 生成物），这里只声明。 */")
    for point in table.points:
        ret_type, params = c_signature(point.signature)
        out.append(f"{ret_type} tc_pt_{point.symbol_name}({params});")
    out.extend(["", "const tc_point k_points[] = {"])
    for point in table.points:
        out.extend([
            "    {",
            f'        .alias = "{point.alias}",',
            f"        .module = {C_MODULES[point.module]},",
            f"        .kind = {C_POINT_KINDS[point.kind]},",
            f"        .rva = 0x{point.rva:x}u,",
            f"        .prologue = k_prologue_{point.symbol_name},",
            f"        .prologue_len = {len(point.prologue)},",
            f"        .sig = &k_sig_{point.signature.label},",
            f"        .copy_bytes = {point.copy_bytes},",
            f"        .thunk = (void*)tc_pt_{point.symbol_name},",
            "    },",
        ])
    out.extend([
        "};",
        "const unsigned k_points_count = sizeof k_points / sizeof k_points[0];",
        "",
        f"const uint32_t k_points_build_id = {table.build_id}u;"
        f" /* game_build_id={table.build_id_text}，仅信息展示 */",
        "/* 构建身份：三个字段与进程内读同一张 PE 头得到的一致才算同一份构建。 */",
        "const tc_pe_id k_points_pe_id = {",
        f"    .image_size = 0x{table.pe_id[0]:x}u,",
        f"    .timestamp = 0x{table.pe_id[1]:x}u,",
        f"    .checksum = 0x{table.pe_id[2]:x}u,",
        "};",
        f'const char k_points_stamp[] = "{table.stamp}";',
        "",
    ])
    return "\n".join(out)


# ------------------------------------------------------------------ 生成 thunks_gen.c

def c_signature(sig: Signature) -> tuple[str, str]:
    """→ (返回类型, 形参列表)。`points_gen.c` 的声明与 thunks_gen.c 的定义共用这一处，
    免得两边各自漂开（C 里原型不一致是 UB，而且是那种只在雨天出事的 UB）。"""
    params = ", ".join(
        f"{C_PARAM_TYPES[(kind, width)]} a{index}"
        for index, (kind, width) in enumerate(zip(sig.args, sig.widths, strict=True))
    )
    # 返回值一律用 uint64_t 接，由 thunk 自己按 ret_width 掩码。**不能**写窄类型：C 只保证
    # 「返回窄类型时低 N 位有效」，gcc 对 `return (unsigned char)x` 会省掉清零，脏高位就漏
    # 给调用方了（反汇编实测：`call tc_dispatch` 之后直接 ret，没有 movzbl）。游戏读 eax 判断
    # bool 时，脏高位会把 false 当成 true。
    ret = "void" if sig.ret == signatures.TC_VOID else "uint64_t"
    return ret, params or "void"


def _block_slot(kind: int, width: int, name: str) -> str:
    """一个实参落进 param_block 的表达式。INT/4 要经 int64_t 符号扩展 —— 窄形参的高位
    是调用方垃圾，直接 `(uint64_t)` 会把垃圾当值。"""
    if (kind, width) == (signatures.TC_INT, 4):
        return f"(uint64_t)(int64_t){name}"
    return f"(uint64_t){name}"


def render_thunks(table: Table) -> str:
    out: list[str] = [
        "/* 生成物：不要手改。改 tools/signatures.py 后重跑 tools/gen_points.py。",
        " *",
        f" * {table.stamp}",
        " *",
        " * 返回值按 ret_width 掩码，不能改成写窄返回类型：C 不保证高位清零（反汇编实测",
        " * 无 movzbl），脏高位会让游戏把 false 读成 true。",
        " */",
        "#include <stdint.h>",
        "",
        ATTACH_THUNK_ABI_INCLUDE,
        "",
    ]
    for index, point in enumerate(table.points):
        sig = point.signature
        ret_type, params = c_signature(sig)
        name = f"tc_pt_{point.symbol_name}"
        out.append(f"/* {point.alias}（签名 {sig.label}），point_index = {index} */")
        out.append("__attribute__((noinline, used))")
        out.append(f"{ret_type} {name}({params})")
        out.append("{")
        if sig.argc == 0:
            block = "NULL"
        else:
            slots = ", ".join(
                _block_slot(kind, width, f"a{index2}")
                for index2, (kind, width) in enumerate(zip(sig.args, sig.widths, strict=True))
            )
            out.append(f"    const uint64_t blk[{sig.argc}] = {{ {slots} }};")
            block = "blk"
        if sig.ret == signatures.TC_VOID:
            out.append(f"    (void)tc_dispatch({index}u, {block});")
        else:
            mask = {1: "0xFFull", 4: "0xFFFFFFFFull"}.get(sig.ret_width, "~0ull")
            out.append(f"    return tc_dispatch({index}u, {block}) & {mask};")
        out.append("}")
        out.append("")
    return "\n".join(out)


def write_outputs(points_text: str, thunks_text: str) -> None:
    for path, text in ((POINTS_OUT, points_text), (THUNKS_OUT, thunks_text)):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")


# ------------------------------------------------------------------ 漂移校验

# `Table.stamp` 里唯一含现场时间的那一段（`tools/gen_points.py v1 | <ISO> | exe pe=… | game_build_id=…`）。
# 归一化成固定占位符之后才能逐字节比：不归一化的话每次重跑都比出「差异」，而那差异只是时间。
_STAMP_TS = re.compile(r"(tools/gen_points\.py v\d+ \| )\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z")
STAMP_TS_PLACEHOLDER = "<TIMESTAMP>"


def normalise_stamp_ts(text: str) -> str:
    """把生成物里两处现场时间（注释头 + `k_points_stamp[]`）换成固定占位符。

    两处是**同一个** `table.stamp`，所以一条正则同时覆盖：注释行是 ` * {stamp}`，
    代码行是 `const char k_points_stamp[] = "{stamp}";`。thunks_gen.c 只有注释那一处。
    """
    return _STAMP_TS.sub(lambda m: m.group(1) + STAMP_TS_PLACEHOLDER, text)


def _print_diff(name: str, disk: str, memory: str) -> None:
    """只打**前几处**差异（行号 + 内容）：漂移通常是「忘了重跑」的整表差异，前几行就够定位。

    整份 unified diff 有几十行（点表一行一个点），打进日志反而把真正要看的那几行埋了。
    """
    disk_lines, mem_lines = disk.splitlines(), memory.splitlines()
    shown = 0
    for index, (old, new) in enumerate(zip(disk_lines, mem_lines, strict=False)):
        if old != new:
            print(f"  {name}:{index + 1} 磁盘={old!r}", file=sys.stderr)
            print(f"  {name}:{index + 1} 内存={new!r}", file=sys.stderr)
            shown += 1
            if shown >= 5:
                break
    if len(disk_lines) != len(mem_lines) and shown < 5:
        longer = "磁盘" if len(disk_lines) > len(mem_lines) else "内存"
        lo, hi = sorted((len(disk_lines), len(mem_lines)))
        print(f"  {name}: 行数不同（磁盘 {len(disk_lines)} / 内存 {len(mem_lines)}，"
              f"{longer}多出第 {lo + 1}..{hi} 行）", file=sys.stderr)


def check_drift(points_text: str, thunks_text: str) -> bool:
    """内存里的渲染结果与磁盘工作区逐字节比（时间戳先归一化）。True = 未漂。

    比对与**报差异**用的是同一份归一化文本：两边先换成占位符再 diff，报出来的就只剩真差异 ——
    否则每份报告都先摆两行时间戳，读者会以为漂移就是时间（而那恰恰是被故意忽略的那部分）。
    """
    ok = True
    for path, memory in ((POINTS_OUT, points_text), (THUNKS_OUT, thunks_text)):
        try:
            disk = path.read_text(encoding="utf-8")
        except OSError as exc:
            print(f"读不到 {path.relative_to(_REPO)}：{exc}", file=sys.stderr)
            ok = False
            continue
        disk_n, memory_n = normalise_stamp_ts(disk), normalise_stamp_ts(memory)
        if disk_n == memory_n:
            continue
        ok = False
        print(f"{path.relative_to(_REPO)} 与生成器输出不一致（磁盘旧了）：", file=sys.stderr)
        _print_diff(path.name, disk_n, memory_n)
    if not ok:
        print("重新生成：python tools/gen_points.py", file=sys.stderr)
    return ok


# ------------------------------------------------------------------ 命令

def describe(table: Table) -> None:
    for point in table.points:
        hexed = "".join(f"{byte:02x}" for byte in point.prologue)
        print(f"{point.alias:<16} module={point.module_label:<11} "
              f"kind={signatures.KIND_LABELS[point.kind]:<5} rva=0x{point.rva:08x} "
              f"prologue_len={len(point.prologue):<2} hex={hexed:<32} "
              f"sig={point.signature.digest} {point.signature.label} "
              f"copy_bytes={point.copy_bytes}")
        if not point.hookable:
            print(f"    注意：序言不可整块搬移（trampoline 装不上）：{'；'.join(point.blockers)}",
                  file=sys.stderr)
    for alias, reason in table.pending:
        print(f"{alias:<16} PENDING  没有进点表：{reason}")
    signatures_used = len({point.signature.digest for point in table.points})
    print(f"共 {len(table.points)} 个点，{signatures_used} 个唯一签名，"
          f"{len(table.pending)} 个待核实；"
          f"pe=0x{table.pe_id[0]:x}/{table.pe_id[1]:x}/{table.pe_id[2]:x} "
          f"(SizeOfImage/TimeDateStamp/CheckSum) game_build_id={table.build_id_text}")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description=f"生成 {native_paths.POINTS_GEN.relative_to(_REPO)} 与 thunks_gen.c（设计 §4）")
    parser.add_argument("--check", action="store_true",
                        help="只打印点表并校验磁盘上的生成物未漂（时间戳归一化后逐字节比），不写文件")
    args = parser.parse_args(argv)

    try:
        game_dir = tc_common.game_dir()
        print(f"游戏目录：{game_dir}")
        table = build_table(game_dir)
    except TableError as exc:
        print(f"点表做不出来：{exc}", file=sys.stderr)
        return 1
    except (RuntimeError, game_profile.ProfileError, agent_profile.ProfileToolError) as exc:
        print(f"跑不起来：{exc}", file=sys.stderr)
        return 2

    describe(table)
    points_text, thunks_text = render_points(table), render_thunks(table)
    if args.check:
        if check_drift(points_text, thunks_text):
            print(f"未漂：{POINTS_OUT.relative_to(_REPO)}、{THUNKS_OUT.relative_to(_REPO)} 与生成器输出一致")
            return 0
        return 1

    # 两个文件都在校验全通过之后才落盘：任何一处对不上，宁可一个都不写。
    write_outputs(points_text, thunks_text)
    print(f"写入 {POINTS_OUT.relative_to(_REPO)}、{THUNKS_OUT.relative_to(_REPO)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
