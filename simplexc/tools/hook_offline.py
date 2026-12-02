#!python3
"""壳的失败路径 / 熔断 / 回退 / 超时的**离线判据**（一条命令跑完，入库版）。

判据语义与 `tmp/hook_test/harness.py`（一次性前身）一致；相对它的改动只有三处：
工作目录统一到 `tmp/hook_offline/`、每个 case 返回结构化结果（供
`simplexc/tools/check.py` 汇总）、替身改写器由本文件自己落盘（不再依赖 tmp/ 里的散件）。

跑什么
------
| case | 判据 |
|---|---|
| `ours-nosrc`       | mode=ours + **空源码** → 壳自己判 `InternalError`：失败串 `ours: InternalError`、manifest `impl=ours_failed`、hook.log 的 `error`(stage=ours/kind=InternalError) + `impl` 两条都在 |
| `fallback-nosrc`   | mode=ours_with_fallback + 空源码 → 整单转交原版编译器：产物与**同一进程里**原版编译器的产物逐字节相同、manifest `impl=fallback` |
| `ref`              | mode=ref → manifest `impl=ref`、hook.log 有 `impl` 行（回退率的分母） |
| `ours-ok`          | mode=ours + 真源码（`SRC` = 176.si）→ 产物是**我们的**（头 bit62=1）、`impl=ours`、无 `error` 行、同进程重复编译逐字节相同、manifest 记的 out_len/out_sha256 与产物一致 |
| `hir-options`      | 同进程切换四个 HIR 开关的 16 种组合并复位 → blob 和入口与 CLI 一致，严格反例保持原字节 |
| `refcmp`           | reference 不回归：新壳与「改动前」的产物逐字节相同 |
| `timeout-ours`     | 预算 0 → `ours: Timeout`、manifest `impl=ours_failed` |
| `timeout-fallback` | 同上但 ours_with_fallback → 转交参考、manifest `impl=fallback` |
| `ours-budget-ok`   | （超时判据的对照）同一份源码、预算走默认 5 s → ours 成功 |
| `user-err`         | 用户源码错（`USER_ERR_SRC`）→ `ours: UserError @ sema/…`（三轴都在失败串里）；`ours` 与 `ours_with_fallback` **两种模式都不转交**：`impl=ours_failed`、无 `impl=fallback`、无产物文件 |
| `undefined-call`   | ours_with_fallback + 调我们没实现的 `log10(U64 3)` → **必须转交**：`kind=UnsupportedConstruct`、`impl=fallback`、产物与同进程参考产物逐字节相同 |
| `user-syntax-err`  | ours_with_fallback + 真语法错（`USER_SYNTAX_ERR_SRC`）→ `UserError`、**不转交**：`impl=ours_failed`、无 `impl=fallback`、无产物（与上一条成对，才分得清两种坏法） |

`ours-budget-ok` 是 `timeout-ours` 的对照：有了它才能说「超时那条的失败是超预算造成的」，
而不是这份源码本身就走不通。

与 blob 时代的差别（判据语义的变更，逐条理由见 `docs/notes/2026-10-18-m45-shell-judges.md`）
--------------------------------------------------------------------------------------
上一版壳的 ours 段读一个**预编译 blob**（`OURS_BLOB`），于是「blob 缺失」能伪造出失败；
新版壳在进程内调 C++ 编译器核心（`simplexc_compile`），**一个 blob 都不读** ——
`OURS_BLOB` 宏随旧路径一起删掉了，预编译 blob 与 `build/blob_empty.bin` 都不再是输入。
「缺失」这个失败源因此没有了，改用**空源码**：壳对 `slen <= 0` 自己判 `InternalError`
（`native/compile/compile_hook.c` 的 `ours_compile_ours`），失败分类与记账链路（错串前缀 / manifest
`impl` / `error`+`impl` 两条日志）完全一样，`fallback-nosrc` 就拿它当「ours 失败 → 整单
转交参考」的触发点。`ours-ok` 原来断言「产物与改动前逐字节相同」，那个「改动前」指旧壳读
`blob_empty.bin` 拿到的东西 —— 对象已不存在，现在改判三件**仍然可判**的事：产物是我们的
（bit62）/ 同进程可复现（确定性）/ 记账自洽（manifest 的长度与 sha256 与产物一致）。

为什么一个 case 一个进程
------------------------
- 转发层 dll 在 `DllMain` 里**清空** OUT_DIR / OPT_DIR，「加载之后新增了哪些行」只能从
  一次加载算起（上一轮的残留会错位）；
- ctypes 加载的 dll 卸不掉（`FreeLibrary` 也不保证），同一进程里换不了第二份壳；
- 参考产物里烘焙着 `compile_real.dll` 的加载基址，「逐字节相同」只在同一进程、同一个
  `compile_real.dll` 实例上才谈得上 —— 两份壳因此同放 `bin/`，各自的 `ensure_real` 都
  解析到那一份。

两份壳怎么编
------------
两份都是 **CMake 目标**（`CMakeLists.txt` 的「离线判据的两份壳」一节）：判据不再自带
编译命令行 —— 两份壳必须与交付物同一套核心，而 flags / 源文件表只有一处定义时它才成立。
唯一从这里传过去的是 `-DSIMPLEXC_HOOK_OFFLINE_WORK=<本目录>`：那五个路径宏由 CMake 用它算。

- `base`（改动前）：`git show <BASELINE_REF>:tools/compile_hook.c` + 只把 5 个路径宏包一层
  `#ifndef`（值逐字符不变）编成第二份 dll（目标 `hook_offline_base`）。测试构建要换路径，
  而基线壳把路径写死；只包一层 `#ifndef` 不可能改变任何运行期行为，所以它仍是「改动前」的语义。
  **只用于 reference 实现那一趟的 `refcmp`**（`case_refcmp` 里 `set_mode("base", None)`）：
  那版壳的 ours 段读预编译 blob，`build/blob_empty.bin` 与 `OURS_BLOB` 路径都已退役 ——
  拿它跑 ours case 无从判起。
  单文件 C：基线壳不引用 `simplexc_compile`，不需要 C++ 运行库。
- `new`（当前壳，目标 `hook_offline_new`）：源文件表与产品 `hook` **同一份** —— 判据编出来的
  必须是交付物的同一套核心。
- 路径宏（`OUT_DIR` / `OPT_DIR` / `HOOK_LOG_DIR` / `OPT_INI` / `OPT_SCRIPT`）只给**壳**的编译
  （case 之间的隔离全靠它们）；链接那一步不需要它们。
- `LLVM-C.dll` 拷进 `bin/`：ctypes 用 LOAD_WITH_ALTERED_SEARCH_PATH 加载 dll，依赖从
  **被加载 dll 自己的目录**开始找 —— `compile_real.dll` 的 libgcc / libwinpthread 现在就
  靠这个机制从 `bin/` 里被找到，新壳的 LLVM 依赖同理。

⚠ `baseline_differs` 比的是「工作区壳 vs `BASELINE_REF` 的壳」（不是 HEAD）：工作区那版接了
真编译器，两份源码必然不同 → True 是常态；工作区自己退回基线源时才报 False，那时 `refcmp`
退化成「自己比自己」—— 别把 False 当成「参考不回归」的证据。

⚠ `baseline_differs` **不是**通过条件（一个 case 都不读它，只记进 facts 与 check.py 的
摘要）：两份 dll 用**不同形状**的目标编（单文件 C vs C+C++ 链核心），`refcmp` 判的是
两者在 reference 模式下转发给 `compile_real.dll` 的产物，与这个标志无关。

⚠ 不碰 `tmp/hook/` 与 `tmp/opt/`：路径宏全部 `-D` 到 `tmp/hook_offline/` 下。
`HOOK_LOG_DIR`（hook.log 所在的目录，工作区壳的默认值是 OUT_DIR = `tmp/hook/`）也 `-D`
到 case 的 `opt/` —— `snapshot()` 就是从那里读日志的。

用法
----
    python simplexc/tools/hook_offline.py                 # 先 build，再每个 case 一个子进程
    python simplexc/tools/hook_offline.py --list
    python simplexc/tools/hook_offline.py --case ours-nosrc
    python simplexc/tools/hook_offline.py --json tmp/hook_offline/last.json

退出码 0 = 全过。
"""
from __future__ import annotations

import argparse
import contextlib
import ctypes
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import time
from collections import OrderedDict

HERE = os.path.dirname(os.path.abspath(__file__))
SIMPLEXC = os.path.dirname(HERE)
ROOT = os.path.dirname(SIMPLEXC)                       # tc-toolkit/
# 游戏目录不写死（装在哪是机器的事）：`libs/tc_common.py` 是唯一一处定义。
# 把**仓库根**塞进 sys.path 再走 `libs.` 前缀 —— 与 tools/watch_freq.py 同一拼法：
# 静态检查器（pyright）只认这种，`sys.path` 里塞 <repo>/tools 它解析不到。
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from libs import paths  # noqa: E402
from libs.tc_common import game_dir  # noqa: E402

WORK = os.path.join(paths.tmp_dir(), "hook_offline")
BIN = os.path.join(WORK, "bin")                        # 两份壳 + compile_real.dll 同居一处
RESULT_DIR = os.path.join(WORK, "results")
STUB = os.path.join(WORK, "tools", "rewrite_stub.py")
BASE_SRC = os.path.join(WORK, "compile_hook_base.c")
HOOK_SRC = os.path.join(ROOT, "native", "compile", "compile_hook.c")
# 基线壳钉在「壳接上 C++ 核心」那一笔（451e1e2）的父：只有那版才是 `refcmp` 原文里的
# 「改动前」—— 它单文件 gcc 编得动。取不到就报错、**不退回 HEAD**：HEAD 已是新壳，退回等于
# 偷偷把 base 换成「链核心的壳」，「编不动」会被误读成「壳坏了」。
BASELINE_COMMIT = "451e1e2"              # 把 ours 段改成进程内调编译核心的那一笔
BASELINE_REF = f"{BASELINE_COMMIT}^"     # 它的父 = 单文件编得动的「改动前」壳
BASELINE_SRC = f"{BASELINE_REF}:tools/compile_hook.c"
SRC = os.path.join(SIMPLEXC, "corpus", "src", "176.si")
HIR_OPTIONS_SRC = os.path.join(SIMPLEXC, "corpus", "rv32im", "rv32im-2026-11-19.si")
HIR_OPTIONS = (
    "exclusive_buses",
    "fold_bit_broadcasts",
    "division_demand",
    "multiply_demand",
    "selection_networks",
    "decoder_dispatch",
)
HIR_OPTIONS_ALL = "".join(f"{key} = on\n" for key in HIR_OPTIONS)

# 用户源码错的最小 `.si`（**内联**，不进 `corpus/src/`：语料目录有 manifest，多一个文件会打破
# `recompile_corpus.py --check` 的条数判据）。`1 == "x"` 落在 sema 的 `unify` 里
# （`Str 与整数混用`，责任轴 = UserSource）—— 它过了词法/语法，靠 sema 才拒。
USER_ERR_SRC = b'main: while true {\n    if 1 == "x" { }\n}\n'

# 未实现的函数：`log10` 只在前缀里有 `def`，`stdlib = off` 时我们什么都不发。这条源码过词法/语法层，
# 只在**解析未定义的函数**那一步停 —— 而那一处的责任轴必须是 `Unimplemented`（`4c147ef`）。
# ⚠ 探针名字是**易腐的**：本 case 依赖「off 路径不实现 `log10`」。哪天补上它，这条要换成下一个
# 仍未实现的函数（原来的探针是 `hex`，off 路径补上 `str`/`hex`/`bin` 之后就不能用了）。
# 实参写成 `U64 3` 不是口味：参考实现自己编 `log10(3)`（Int 字面量）会 COMPILER ERROR 崩掉，
# `log10(U64 3)` 才编得过 —— 而本 case 的判据 ④ 要求「参考那次真的成功」。
UNDEFINED_CALL_SRC = b'main: while true {\n    let s = log10(U64 3)\n}\n'

# 真语法错（`(` 后面直接 `}`）：责任轴 = UserSource、阶段 = parse → 壳判 `UserError`。
USER_SYNTAX_ERR_SRC = b'main: while true {\n    let x = (1 + \n}\n'

# 为什么是 176.si（这里的 ours 系 case 只要「一份能编过的真源码」）：它是当前 98 份里逐 tick 全等的
# 三份之一。换掉旧值 058.si 是因为它现在编不过 —— 那是 lowering 的已知缺口（由 `tools/m5/coverage.py`
# 的覆盖表跟踪），不是壳的回归；判据入口红着会淹没真信号。
MAX_PRODUCT_MB = 64               # 产物长度的合理上限（与壳的 dump() 上限一致）；超过就当没拿到产物
CASE_TIMEOUT = 300.0              # 单个 case 子进程的超时秒数
DEFAULT_BUDGET = 5000             # 壳里 ours 段的默认预算（毫秒），用于人读输出

VARIANTS = {
    "new": {"root": os.path.join(WORK, "new"), "dll": os.path.join(BIN, "compile_hook_new.dll")},
    "base": {"root": os.path.join(WORK, "base"), "dll": os.path.join(BIN, "compile_hook_base.dll")},
}

# 替身改写器：为什么不用真的 tools/optimize_image.py，见下面这段自己的 docstring。
STUB_SOURCE = '''#!python3
"""转发层离线判据的**替身改写器**（由 `simplexc/tools/hook_offline.py` 落盘）。

为什么不用真的 `tools/optimize_image.py`：它会 `import hook_log`，而 `hook_log.PATH`
是按自身位置算的 —— 写死在 `tmp/opt/hook.log`。离线判据不该往那份活日志里掺行
（bench_rewrite 靠数它的新行），所以测试构建把 OPT_SCRIPT 指到这个替身：它只做
「等长搬运」（raw → opt，逐字节相同），不碰任何共享状态。

接口与真脚本一致：`--in <raw> --out <opt> [--entry <hex>] [--mode <值>]`；
不写 `<num>.entry.txt`（等长搬运没有新入口偏移，转发层于是不动 Result[2]）。
"""
import argparse
import shutil
import sys


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--in", dest="src", required=True)
    ap.add_argument("--out", dest="dst", required=True)
    ap.add_argument("--entry")
    ap.add_argument("--mode")
    args = ap.parse_args()
    shutil.copyfile(args.src, args.dst)
    print(f"stub rewrite: {args.src} -> {args.dst} (mode={args.mode})", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
'''


def utf8_stdout():
    """控制台是 GBK（chcp 936），中文/→/≠ 会花掉 —— 与 tools/deploy_compile_hook.py 同一处理。

    标准输出与标准错误都换：失败原因走 stderr，它比摘要更需要能读。
    """
    for stream in (sys.stdout, sys.stderr):         # 报错信息比摘要更需要能读
        rec = getattr(stream, "reconfigure", None)
        if rec:
            with contextlib.suppress(Exception):
                rec(encoding="utf-8", errors="replace")


class BuildError(RuntimeError):
    """构建前置条件不满足（工具链 / LLVM / 游戏目录）：整批判据都用不了。"""


def _load_build():
    """加载同目录的 `build.py` —— 它现在是唯一的构建入口（configure + `cmake --build --target`）。

    构建定义（flags、源文件表、测试壳的路径宏）全在 `CMakeLists.txt`；`build.py` 只提供
    「configure 怎么发、target 怎么建」这两条命令，判据不再自己拼一份。
    按路径 importlib 加载而不是 `import build`：不依赖 sys.path 恰好有本目录
    （`check.py` 也是用同样的写法加载本文件），也不往 sys.path 里塞东西。
    """
    path = os.path.join(HERE, "build.py")
    spec = importlib.util.spec_from_file_location("simplexc_build", path)
    if spec is None or spec.loader is None:
        raise BuildError(f"加载不了 {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# ---- 目录与构建 ---------------------------------------------------------
def vdirs(v):
    root = VARIANTS[v]["root"]
    return {"root": root, "out": os.path.join(root, "out"), "opt": os.path.join(root, "opt"),
            "ini": os.path.join(root, "opt.ini")}


def baseline_source_bytes():
    """基线壳（`BASELINE_SRC`）的原字节。"""
    try:
        return subprocess.check_output(["git", "-C", ROOT, "show", BASELINE_SRC])
    except (OSError, subprocess.CalledProcessError) as e:
        raise BuildError(
            f"取不到 {BASELINE_SRC}（{e}）—— 基线 dll 编不出来。这个 ref 要求本仓本地历史里有"
            f" {BASELINE_COMMIT}（壳接上 C++ 核心那一笔）的父提交；深克隆 / 改写过历史就自己取回那笔"
        ) from e


def baseline_source_text():
    """基线壳 + **纯机械**的路径宏 #ifndef 化（默认值逐字符不变）。"""
    text = baseline_source_bytes().decode("utf-8")
    # 为什么是这 5 个：CMake 里那份路径宏只要挡 OUT_DIR / OPT_DIR / OPT_INI / OPT_SCRIPT（HOOK_LOG_DIR
    # 在基线源里本来就带 #ifndef），第 5 个 OURS_BLOB 是基线壳自己的路径宏（没有 -D）。挡不住的
    # 后果：那份 dll 按写死的默认值往 tmp/hook/ 的活数据里写（加载时还会清空它）。
    names = {"OUT_DIR", "OPT_DIR", "OPT_SCRIPT", "OPT_INI", "OURS_BLOB"}
    out, wrapped = [], 0
    for ln in text.split("\n"):
        parts = ln.split()
        if ln.startswith("#define ") and len(parts) > 1 and parts[1] in names:
            out.append(f"#ifndef {parts[1]}")
            out.append(ln)
            out.append("#endif")
            wrapped += 1
        else:
            out.append(ln)
    if wrapped != 5:
        raise BuildError(f"机械补丁只该命中 5 个路径宏，实得 {wrapped} 个 —— "
                         f"{BASELINE_SRC} 的结构变了")
    return "\n".join(out)


def baseline_info():
    """基线壳（`BASELINE_REF`）与工作区是不是同一份（同一份时 `refcmp` 会退化成自比）。

    比较前把 CRLF 归一化：`core.autocrlf=true` 让 blob 存 LF、工作区是 CRLF，
    逐字节比会把「内容相同」误报成「改过」。
    """
    base = baseline_source_bytes().replace(b"\r\n", b"\n")
    try:
        with open(HOOK_SRC, "rb") as f:
            worktree = f.read().replace(b"\r\n", b"\n")
    except OSError as e:
        raise BuildError(f"读不了工作区壳的源码 {HOOK_SRC}：{e}") from e
    return {"baseline_sha256": hashlib.sha256(base).hexdigest()[:16],
            "worktree_sha256": hashlib.sha256(worktree).hexdigest()[:16],
            "baseline_differs": base != worktree}


def build(verbose=True, *, with_cli=False):
    """准备目录、落替身改写器与基线壳源码，然后让 CMake 编出两份 dll。

    构建定义全在 `CMakeLists.txt`：目标 `hook_offline_new` / `hook_offline_base` 与产品 `hook`
    共用同一套核心源文件表，差的是那五个路径宏；宏的值由 CMake 从 `SIMPLEXC_HOOK_OFFLINE_WORK`
    算出来，所以这里只传「工作目录在哪」这一个值。
    返回结构化结果（ok / 命令 / rc / 基线信息）。
    """
    t0 = time.perf_counter()
    bm = _load_build()              # build.py：唯一的构建入口（configure + `cmake --build --target`）
    # 顺序与 cmake/FindLLVMC.cmake 一致，判据也一致（有 include/llvm-c/Core.h 才算一份 LLVM）：
    # 两份位置各查各的，否则这里认的 LLVM 和 CMake 认的可能不是同一份，报错会指错地方。
    llvm_root = next((r for r in (os.environ.get("TC_LLVM_DIR"),
                                  os.path.join(SIMPLEXC, ".deps", "llvm"),
                                  os.path.join(ROOT, "build", "llvm"))
                      if r and os.path.isfile(os.path.join(r, "include", "llvm-c", "Core.h"))), None)
    if llvm_root is None:
        raise BuildError("找不到 LLVM-C：$TC_LLVM_DIR、simplexc/.deps/llvm、build/llvm 三处都没有 "
                         "include/llvm-c/Core.h —— 跑 python simplexc/tools/fetch_llvm.py 补齐（资产不进 git）")
    llvm_lib = os.path.join(llvm_root, "lib", "libLLVM-C.a")
    if not os.path.isfile(llvm_lib):
        raise BuildError(f"找不到 {llvm_lib} —— 新壳要链 LLVM-C；跑 python simplexc/tools/fetch_llvm.py 补齐")
    llvm_dll = next((p for p in (os.path.join(llvm_root, "bin", "LLVM-C.dll"),
                                 os.path.join(llvm_root, "LLVM-C.dll"))
                     if os.path.isfile(p)), None)
    if llvm_dll is None:
        raise BuildError(f"找不到 LLVM-C.dll（{llvm_root}/bin/ 或 {llvm_root}/）—— 新壳加载时会缺依赖；"
                         "跑 python simplexc/tools/fetch_llvm.py 补齐")
    for v in VARIANTS:
        d = vdirs(v)
        for key in ("out", "opt"):
            try:
                os.makedirs(d[key], exist_ok=True)
            except OSError as e:
                raise BuildError(f"建不了 {v} 的 {key} 目录 {d[key]}：{e}") from e
    stub_dir = os.path.dirname(STUB)
    try:
        os.makedirs(stub_dir, exist_ok=True)
    except OSError as e:
        raise BuildError(f"建不了替身改写器的目录 {stub_dir}：{e}") from e
    try:
        os.makedirs(BIN, exist_ok=True)
    except OSError as e:
        raise BuildError(f"建不了 {BIN}（两份壳要同居在这里）：{e}") from e
    try:
        with open(STUB, "w", encoding="utf-8", newline="\n") as f:
            f.write(STUB_SOURCE)
    except OSError as e:
        raise BuildError(f"写不了替身改写器 {STUB}：{e}") from e
    # 游戏目录现算而不是模块级常量：导入本文件（`check.py` 就是按路径加载它）不该要求
    # 这台机器上装着游戏，真缺东西在下面这个循环里报成 BuildError。
    game = game_dir()
    for dep in ("compile_real.dll", "libgcc_s_seh-1.dll", "libwinpthread-1.dll"):
        src = os.path.join(game, dep)
        if not os.path.isfile(src):
            raise BuildError(f"游戏目录里没有 {dep}：{src}（Steam 更新后路径变了？）")
        shutil.copyfile(src, os.path.join(BIN, dep))
    # LLVM-C.dll 与两份壳同居：加载 dll 时依赖从**被加载 dll 自己的目录**开始找
    # （compile_real.dll 的 libgcc/libwinpthread 就是靠这个机制从 bin/ 里找到的）。
    shutil.copyfile(llvm_dll, os.path.join(BIN, "LLVM-C.dll"))
    try:
        with open(BASE_SRC, "w", encoding="utf-8", newline="") as f:
            f.write(baseline_source_text())
    except OSError as e:
        raise BuildError(f"写不了基线壳源码 {BASE_SRC}：{e}（基线 dll 编不出来，refcmp 判不了）") from e

    # configure 每次都跑：工作目录是 cache 变量，换了值必须让它追上（跑一次约 1 s）。
    targets = ["hook_offline_new", "hook_offline_base"]
    if with_cli:
        targets.append("simplexc_cli")
    cmds = [
        bm.configure_command([f"-DSIMPLEXC_HOOK_OFFLINE_WORK={WORK.replace(chr(92), '/')}"]),
        bm.build_command(targets),
    ]
    rcs = []
    for cmd in cmds:
        if verbose:
            print("$ " + " ".join(cmd), flush=True)
        rc = subprocess.call(cmd, cwd=ROOT)
        if verbose:
            print(f"  rc={rc}", flush=True)
        rcs.append(rc)
    missing = [v for v in VARIANTS if not os.path.isfile(VARIANTS[v]["dll"])]
    if missing and verbose:
        print("构建报成功但没有产物：" + "、".join(VARIANTS[v]["dll"] for v in missing), flush=True)
    res = {"ok": all(rc == 0 for rc in rcs) and not missing,
           "seconds": round(time.perf_counter() - t0, 3),
           "commands": cmds, "rc": rcs,
           "dll": {v: VARIANTS[v]["dll"] for v in VARIANTS},
           "llvm_dll": llvm_dll,
           "workdir": WORK}
    res.update(baseline_info())
    return res


# ---- 调用与打印 ---------------------------------------------------------
class NimStr(ctypes.Structure):
    _fields_ = [("len", ctypes.c_ssize_t), ("ptr", ctypes.c_void_p)]


def load_dll(path):
    dll = ctypes.CDLL(path)
    dll.compile.restype = ctypes.c_void_p
    dll.compile.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
    return dll


def load_and_snapshot(v):
    """**加载之后**再快照：DllMain 加载时会清 OUT_DIR / OPT_DIR，
    所以「新增行」必须从清完之后的空文件开始算（否则上一轮的残留会错位）。"""
    dll = load_dll(VARIANTS[v]["dll"])
    return dll, snapshot(v)


_KEEP = []


def call_compile(dll, source):
    keep = ctypes.create_string_buffer(8 + len(source) + 1)
    struct.pack_into("<q", keep, 0, len(source))
    keep[8:8 + len(source)] = source
    src = NimStr(len(source), ctypes.cast(keep, ctypes.c_void_p))
    out = ctypes.create_string_buffer(64)
    ctypes.memset(out, 0xCC, 64)
    ret = dll.compile(out, ctypes.byref(src), 0)
    _KEEP.append((keep, src, out))        # 缓冲必须活到进程结束（ctypes 不持有引用）
    return out.raw, ret


def unpack(raw):
    return struct.unpack_from("<5Q", raw, 0)


def err_bytes(raw):
    q = unpack(raw)
    if q[3] and q[4]:
        return ctypes.string_at(q[4], min(q[3], 4096))
    return b""


def product_bytes(raw):
    """产物字节；长度不合理（0 / 超过壳自己的上限）就当没拿到 —— 调用方只看 None。"""
    q = unpack(raw)
    if q[0] and q[1] and q[0] < (MAX_PRODUCT_MB << 20):
        return ctypes.string_at(q[1], q[0])
    return None


def _lines(path):
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return [ln.rstrip("\r\n") for ln in f if ln.strip()]
    except OSError:
        return []


def snapshot(v):
    d = vdirs(v)
    return {"manifest": _lines(os.path.join(d["out"], "manifest.tsv")),
            "log": _lines(os.path.join(d["opt"], "hook.log"))}


def manifest_rows(lines):
    """manifest.tsv 的数据行（第一行是表头）。壳在加载后新建文件，所以每次都是新表头。"""
    if not lines:
        return []
    hdr = lines[0].split("\t")
    return [dict(zip(hdr, ln.split("\t"), strict=False)) for ln in lines[1:]]


def log_records(lines):
    """hook.log 的 `时间 \\t 编号 \\t 事件 \\t key=value ...` 行。"""
    out = []
    for ln in lines:
        parts = ln.split("\t")
        if len(parts) < 3:
            continue
        kv = {}
        for item in parts[3:]:
            if "=" in item:
                k, val = item.split("=", 1)
                kv[k] = val
        out.append({"time": parts[0], "seq": parts[1], "event": parts[2], "kv": kv})
    return out


def find_log(records, event, **want):
    return [r for r in records
            if r["event"] == event and all(r["kv"].get(k) == val for k, val in want.items())]


def set_mode(v, mode, extra=""):
    """写壳读的 opt.ini（每次重写整份，case 之间互不影响）。

    `mode=None` = 不写 `compiler` 键：基线壳（`BASELINE_REF` 那版源码）合法值还是改名之前的旧名，
    而它的「缺失键兜底」就是参考实现 —— 不写键反而比写一个它认不出的值更直白（后者靠的是
    「非法值静默落到兜底」，正是 pitfalls 里那条）。
    """
    d = vdirs(v)
    head = "" if mode is None else f"compiler = {mode}\n"
    try:
        with open(d["ini"], "w", encoding="ascii") as f:
            f.write(f"[opt]\n{head}{extra}")
    except OSError as e:
        raise BuildError(f"写不了壳读的 opt.ini {d['ini']}：{e}") from e


def source_bytes():
    try:
        with open(SRC, "rb") as f:
            return f.read()
    except OSError as e:
        raise BuildError(f"读不了判据用的语料 {SRC}：{e}") from e


class Case:
    """一个 case 的记录器：checks 决定通过与否，facts 只供人读与 JSON 汇总。"""

    def __init__(self, name, title):
        self.name = name
        self.title = title
        self.checks = OrderedDict()
        self.facts = OrderedDict()
        self.output = []

    def say(self, msg=""):
        print(msg, flush=True)
        self.output.append(msg)

    def check(self, key, ok, detail=""):
        ok = bool(ok)
        self.checks[key] = ok
        tail = f"：{detail}" if detail else ""
        self.say(f"  [{'OK  ' if ok else 'FAIL'}] {key}{tail}")
        return ok

    def fact(self, key, value):
        self.facts[key] = value
        return value

    @property
    def passed(self):
        return bool(self.checks) and all(self.checks.values())

    def to_dict(self):
        return {"name": self.name, "title": self.title, "passed": self.passed,
                "checks": dict(self.checks), "facts": dict(self.facts),
                "output": self.output}


def show_result(c, tag, raw, ret=None):
    q = unpack(raw)
    retxt = "NULL" if not ret else f"0x{ret:X}"
    c.say(f"  {tag}: out_len={q[0]} out_ptr=0x{q[1]:X} entry=0x{q[2]:X} "
          f"err_len={q[3]} err_ptr=0x{q[4]:X} 返回={retxt}")
    eb = err_bytes(raw)
    if eb:
        c.say(f"    失败串：{eb!r}")
    prod = product_bytes(raw)
    if prod is not None:
        hdr = struct.unpack_from("<Q", prod, 0)[0]
        c.say(f"    产物：头=0x{hdr:016X} bit62={(hdr >> 62) & 1} "
              f"sha256={hashlib.sha256(prod).hexdigest()[:16]}")
    return q, prod


def show_delta(c, v, before, tag=""):
    """打印并返回「加载之后新增」的 manifest 数据行与 hook.log 记录。"""
    now = snapshot(v)
    rows = manifest_rows(now["manifest"][len(before["manifest"]):])
    recs = log_records(now["log"][len(before["log"]):])
    c.say(f"  {tag}新增 manifest 数据行 {len(rows)}、hook.log 记录 {len(recs)}")
    for r in rows:
        c.say(f"    manifest: impl={r.get('impl')} out_len={r.get('out_len')} "
              f"r3={r.get('r3')} r4={r.get('r4')}")
    for r in recs:
        kv = " ".join(f"{k}={val}" for k, val in r["kv"].items())
        c.say(f"    log: {r['seq']} {r['event']} {kv}")
    return rows, recs


def error_records(recs):
    return [r for r in recs if r["event"] == "error"]


def last_impl(rows):
    return rows[-1].get("impl") if rows else "（没有新行）"


def note_baseline(c):
    """把「基线是否同源」写进 facts，退化时人读输出里也要看得见。"""
    info = baseline_info()
    c.fact("baseline_differs", info["baseline_differs"])
    if not info["baseline_differs"]:
        c.say(f"  ⚠ 工作区壳与 {BASELINE_REF} 的壳同源：这一条退化成自己比自己")
    return info


# ---- cases --------------------------------------------------------------
def case_ours_nosrc(c):
    """mode=ours + 空源码 → 壳自己判 InternalError：失败串 / manifest impl=ours_failed / error+impl 两条日志。

    为什么拿空源码当失败触发点：新版壳的 ours 段不再读预编译 blob（`OURS_BLOB` 宏已删），
    「blob 缺失」造不出失败了；`slen <= 0` 是壳自己（`ours_compile_ours`）判的 `InternalError`，
    走的仍是同一条失败分类与记账链路 —— 这一条守的就是那条链路。
    """
    set_mode("new", "ours")
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    dll, before = load_and_snapshot("new")
    raw, ret = call_compile(dll, b"")            # 空源码：NimStr.len = 0，ptr 仍是有效指针
    q, _prod = show_result(c, "ours-nosrc", raw, ret)
    rows, recs = show_delta(c, "new", before)
    eb = err_bytes(raw)
    c.fact("err_text", eb.decode("utf-8", "replace"))
    c.check("out_len_zero", q[0] == 0, f"out_len={q[0]}")
    c.check("out_ptr_null", q[1] == 0, f"out_ptr=0x{q[1]:X}（失败时不能留悬垂指针）")
    c.check("err_len_nonzero", q[3] != 0, f"err_len={q[3]}")
    c.check("err_text_internal_error", eb.startswith(b"ours: ") and b"InternalError" in eb, repr(eb))
    c.check("manifest_impl_ours_failed", bool(rows) and rows[-1].get("impl") == "ours_failed",
            f"impl={last_impl(rows)}")
    c.check("log_error_stage_ours",
            bool(find_log(recs, "error", stage="ours", kind="InternalError")))
    c.check("log_impl_ours_failed",
            bool(find_log(recs, "impl", impl="ours_failed", mode="ours")))


def case_fallback_nosrc(c):
    """空源码 + mode=ours_with_fallback → ours 判 InternalError → 整单转交参考（产物逐字节相同）。"""
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    # 先把这份源码的参考产物在**同一进程、同一个 compile_real.dll 实例**里拿一份作对照
    set_mode("new", "ref")
    dll, before = load_and_snapshot("new")
    raw_ref, ret_ref = call_compile(dll, b"")
    q_ref, prod_ref = show_result(c, "reference（先跑，作对照）", raw_ref, ret_ref)
    show_delta(c, "new", before, "reference ")
    # 再换成 ours_with_fallback：ours 拿不到源码（InternalError）→ 应当整单转交参考
    set_mode("new", "ours_with_fallback")
    raw_fb, ret_fb = call_compile(dll, b"")
    q_fb, prod_fb = show_result(c, "ours_with_fallback（空源码）", raw_fb, ret_fb)
    rows, recs = show_delta(c, "new", before, "fallback ")
    len_ref = None if prod_ref is None else len(prod_ref)
    len_fb = None if prod_fb is None else len(prod_fb)
    c.check("reference_ok", q_ref[3] == 0 and prod_ref is not None,
            f"参考产物 err_len={q_ref[3]}")
    c.check("fallback_err_len_zero", q_fb[3] == 0, f"err_len={q_fb[3]}")
    c.check("fallback_product_equals_reference", prod_fb is not None and prod_fb == prod_ref,
            f"参考长度 {len_ref} / 回退长度 {len_fb}")
    c.check("manifest_impl_fallback", bool(rows) and rows[-1].get("impl") == "fallback",
            f"impl={last_impl(rows)}")
    c.check("log_error_stage_ours", bool(find_log(recs, "error", stage="ours")))
    c.check("log_impl_fallback", bool(find_log(recs, "impl", impl="fallback",
                                              mode="ours_with_fallback")))


def case_ref(c):
    """情形 3：mode=ref → manifest impl=ref / hook.log impl 行（回退率的分母）。"""
    set_mode("new", "ref")
    dll, before = load_and_snapshot("new")
    raw, ret = call_compile(dll, source_bytes())
    q, prod = show_result(c, "ref", raw, ret)
    rows, recs = show_delta(c, "new", before)
    bit62 = ((struct.unpack_from("<Q", prod, 0)[0] >> 62) & 1) if prod else -1
    c.check("err_len_zero", q[3] == 0, f"err_len={q[3]}")
    c.check("product_not_empty", prod is not None and q[0] > 0, f"out_len={q[0]}")
    c.check("product_not_ours", bit62 == 0, f"产物头 bit62={bit62}（我们给游戏的缓冲才置位）")
    c.check("manifest_impl_ref", bool(rows) and rows[-1].get("impl") == "ref",
            f"impl={last_impl(rows)}")
    c.check("log_impl_ref", bool(find_log(recs, "impl", impl="ref")))


def case_ours_ok(c):
    """真源码 + mode=ours → 产物是我们的、同进程可复现、记账自洽、无 error 行。

    为什么不再与「改动前」逐字节比：旧壳的 ours 段读 `build/blob_empty.bin`，那份产物随
    blob 路径一起退役了。改判三件**仍然可判**的事：产物头 bit62（排除了「悄悄回退到参考
    实现」）/ 同进程重复编译逐字节相同（确定性）/ manifest 记的 out_len 与 out_sha256 与
    实际产物一致（记账没坏）。
    """
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    set_mode("new", "ours")
    dll, before = load_and_snapshot("new")
    raw1, ret1 = call_compile(dll, source_bytes())
    q1, prod1 = show_result(c, "ours(第 1 次)", raw1, ret1)
    raw2, ret2 = call_compile(dll, source_bytes())
    q2, prod2 = show_result(c, "ours(第 2 次)", raw2, ret2)
    rows, recs = show_delta(c, "new", before)
    bit62 = ((struct.unpack_from("<Q", prod1, 0)[0] >> 62) & 1) if prod1 else -1
    row = rows[-1] if rows else {}
    sha1 = hashlib.sha256(prod1 or b"").hexdigest()
    sha2 = hashlib.sha256(prod2 or b"").hexdigest()
    c.fact("out_len", q1[0])
    c.fact("entry", f"0x{q1[2]:X}")
    c.fact("product_sha256", sha1[:16])
    c.check("err_len_zero", q1[3] == 0 and q2[3] == 0, f"第1次={q1[3]} 第2次={q2[3]}")
    c.check("product_not_empty", prod1 is not None and q1[0] > 0, f"out_len={q1[0]}")
    c.check("product_is_ours", bit62 == 1, f"产物头 bit62={bit62}（我们给游戏的缓冲才置位）")
    c.check("entry_in_range", 0 <= q1[2] < q1[0], f"entry=0x{q1[2]:X} out_len={q1[0]}")
    c.check("manifest_impl_ours", bool(rows) and rows[-1].get("impl") == "ours",
            f"impl={last_impl(rows)}")
    c.check("no_error_log", not error_records(recs),
            f"{len(error_records(recs))} 条 error")
    c.check("deterministic_in_process", prod2 is not None and prod1 == prod2,
            f"两次 sha256 {sha1[:16]} / {sha2[:16]}")
    c.check("manifest_matches_product",
            row.get("out_len") == str(q2[0]) and row.get("out_sha256") == sha2,
            f"manifest out_len={row.get('out_len')} out_sha256={(row.get('out_sha256') or '')[:16]}"
            f" / 实得 {q2[0]} {sha2[:16]}")


def case_refcmp(c):
    """reference 实现不回归：改动前 vs 改动后，同一进程、同一个 compile_real.dll 实例。"""
    set_mode("new", "ref")
    set_mode("base", None)          # 基线壳的合法值是改名之前的旧名，不写键 = 走它的兜底（参考实现）
    note_baseline(c)
    dll_new, before_new = load_and_snapshot("new")
    raw_new, ret_new = call_compile(dll_new, source_bytes())
    q_new, prod_new = show_result(c, "new", raw_new, ret_new)
    show_delta(c, "new", before_new, "new ")
    dll_base, before_base = load_and_snapshot("base")
    raw_base, ret_base = call_compile(dll_base, source_bytes())
    q_base, prod_base = show_result(c, "base", raw_base, ret_base)
    show_delta(c, "base", before_base, "base ")
    sha_new = hashlib.sha256(prod_new or b"").hexdigest()
    sha_base = hashlib.sha256(prod_base or b"").hexdigest()
    c.fact("sha256_new", sha_new[:16])
    c.fact("sha256_base", sha_base[:16])
    c.check("both_products", prod_new is not None and prod_base is not None)
    c.check("err_len_zero_both", q_new[3] == 0 and q_base[3] == 0,
            f"new={q_new[3]} base={q_base[3]}")
    c.check("byte_identical", prod_new is not None and prod_new == prod_base)


def _case_timeout(c, mode, budget):
    """超时预算：预算 budget 毫秒（None = 走壳的默认 5000）。

    预算 0 = **任何**耗时都算超预算，所以不必再造大输入 —— ours 段真的要编一份源码
    （`SRC`），耗时远大于 0 ms。
    """
    if budget is None:
        os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    else:
        os.environ["TC_OURS_TIMEOUT_MS"] = str(budget)
    set_mode("new", mode)
    dll, before = load_and_snapshot("new")
    raw, ret = call_compile(dll, source_bytes())
    q, _prod = show_result(c, f"timeout({mode})", raw, ret)
    rows, recs = show_delta(c, "new", before)
    c.fact("mode", mode)
    c.fact("budget_ms", f"默认 {DEFAULT_BUDGET}" if budget is None else budget)
    eb = err_bytes(raw)
    c.fact("err_text", eb.decode("utf-8", "replace"))
    c.check("err_len_zero" if mode != "ours" else "err_len_nonzero",
            (q[3] == 0) if mode != "ours" else (q[3] != 0), f"err_len={q[3]}")
    if mode == "ours":
        c.check("err_text_timeout", b"Timeout" in eb, repr(eb))
        c.check("manifest_impl_ours_failed", bool(rows) and rows[-1].get("impl") == "ours_failed",
                f"impl={last_impl(rows)}")
        c.check("log_impl_ours_failed", bool(find_log(recs, "impl", impl="ours_failed")))
    else:
        c.check("out_len_nonzero", q[0] > 0, f"out_len={q[0]}")
        c.check("manifest_impl_fallback", bool(rows) and rows[-1].get("impl") == "fallback",
                f"impl={last_impl(rows)}")
        c.check("log_impl_fallback", bool(find_log(recs, "impl", impl="fallback")))
    c.check("log_error_ours_timeout",
            bool(find_log(recs, "error", stage="ours_timeout", kind="Timeout")))


def case_timeout_ours(c):
    """timeout-ours：mode=ours + 预算 0 → 超时失败（不是悄悄成功）。"""
    _case_timeout(c, "ours", 0)


def case_timeout_fallback(c):
    """timeout-fallback：mode=ours_with_fallback + 预算 0 → 超时后整单转交参考。"""
    _case_timeout(c, "ours_with_fallback", 0)


def case_ours_budget_ok(c):
    """ours-budget-ok：同一份源码 + 预算走默认 5 s → ours 应当成功（`timeout-ours` 的对照）。"""
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    set_mode("new", "ours")
    dll, before = load_and_snapshot("new")
    raw, ret = call_compile(dll, source_bytes())
    q, _prod = show_result(c, "ours-budget-ok", raw, ret)
    rows, recs = show_delta(c, "new", before)
    c.fact("mode", "ours")
    c.fact("budget_ms", f"默认 {DEFAULT_BUDGET}")
    c.check("err_len_zero", q[3] == 0, f"err_len={q[3]}")
    c.check("out_len_nonzero", q[0] > 0, f"out_len={q[0]}")
    c.check("manifest_impl_ours", bool(rows) and rows[-1].get("impl") == "ours",
            f"impl={last_impl(rows)}")
    c.check("no_error_log", not error_records(recs),
            f"{len(error_records(recs))} 条 error")


def case_user_err(c):
    """user-err：用户源码错 → `UserError`，而且**不转交**（`ours` 与 `ours_with_fallback` 都一样）。

    为什么这条要单独判：`InternalError` 在 `ours_with_fallback` 下会触发整单转交参考编译器，
    于是「用户写错源码」会白跑一次参考编译、还往「回退率」的分母里偷一个「我们的 bug」——
    回退率是关掉回退的唯一量化依据。判据因此有四层：
      ① 失败串的前缀是 `ours: UserError`（**不是** `InternalError` / `UnsupportedConstruct`）；
      ② 三轴真的流出了 C 边界：失败串里带 `sema/`（阶段+责任）与行号；
      ③ `impl=ours_failed`，且**没有** `impl=fallback`；
      ④ 没拿到产物：manifest `out_len=0`、目录里没有该 seq 的 `hook_out_NNN.bin`。
    """
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    d = vdirs("new")
    set_mode("new", "ours")
    dll, before = load_and_snapshot("new")
    raw1, ret1 = call_compile(dll, USER_ERR_SRC)
    q1, prod1 = show_result(c, "user-err(ours)", raw1, ret1)
    rows1, _recs1 = show_delta(c, "new", before, "ours ")

    set_mode("new", "ours_with_fallback", extra=HIR_OPTIONS_ALL)
    raw2, ret2 = call_compile(dll, USER_ERR_SRC)
    q2, prod2 = show_result(c, "user-err(ours_with_fallback)", raw2, ret2)
    rows2, recs2 = show_delta(c, "new", before, "fallback ")

    eb1, eb2 = err_bytes(raw1), err_bytes(raw2)
    row1 = rows1[-1] if rows1 else {}
    row2 = rows2[-1] if rows2 else {}
    seq2 = row2.get("seq", "")
    recs2 = [r for r in recs2 if r["seq"] == seq2]      # 只认**这一次**调用的行
    c.fact("err_text", eb2.decode("utf-8", "replace"))
    for tag, eb in (("ours", eb1), ("fallback", eb2)):
        c.check(f"err_text_user_error_{tag}",
                eb.startswith(b"ours: ") and b"UserError" in eb
                and b"InternalError" not in eb and b"UnsupportedConstruct" not in eb, repr(eb))
        c.check(f"err_text_has_axes_{tag}", b"sema/" in eb and "第".encode() in eb, repr(eb))
    c.check("manifest_impl_ours_failed", row1.get("impl") == "ours_failed"
            and row2.get("impl") == "ours_failed", f"impl={last_impl(rows2)}")
    c.check("no_impl_fallback_log", not find_log(recs2, "impl", impl="fallback"),
            f"impl 行：{[r['kv'].get('impl') for r in recs2]}")
    c.check("log_kind_user_error", bool(find_log(recs2, "error", kind="UserError")))
    c.check("no_product", prod1 is None and prod2 is None and q1[0] == 0 and q2[0] == 0,
            f"out_len={q1[0]}/{q2[0]}")
    c.check("manifest_out_len_zero", row1.get("out_len") == "0" and row2.get("out_len") == "0",
            f"out_len={row1.get('out_len')}/{row2.get('out_len')}")
    c.check("no_out_file",
            not os.path.exists(os.path.join(d["out"], f"hook_out_{int(seq2):03d}.bin"))
            if seq2.isdigit() else False, f"seq={seq2}")
    # 进程没死是**本进程**判不了的（崩了就走不到这一行，由子进程 rc 兜）：这里只判两次调用的
    # 失败 Result 形状都对（err_len/err_ptr 非 0），游戏才能走失败分支而不是当成成功。
    c.check("failure_result_shaped", q1[3] != 0 and q1[4] != 0 and q2[3] != 0 and q2[4] != 0,
            f"err_len/ptr：{q1[3]:#x}/{q1[4]:#x}、{q2[3]:#x}/{q2[4]:#x}")


def case_undefined_call(c):
    """未定义的函数（我们没实现的 `log10`）+ ours_with_fallback → **必须转交参考**。

    守的是 `4c147ef` 修的那条回归：这一处若被判成 `UserSource`，壳就会走 `UserError` 那条
    **不转交**的路，游戏里直接报错 —— 而「我们能不能编」的数字看不出来（那组数字只量产物，
    不量游戏能不能跑）。四层判据：① 失败分类是 `UnsupportedConstruct`（不是 `UserError`）；
    ② `impl=fallback` 在 manifest 与 hook.log 里都在；③ 产物与**同一进程、同一个
    `compile_real.dll` 实例**的参考产物逐字节相同（= 那份 blob 来自参考）；④ 参考那次真的成功
    （否则「逐字节相同」可能只是两边都空）。
    """
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    # 这条 case 的前提是「`log10` 对我们来说没实现」。**`stdlib = on` 时它是有定义的**
    # —— 前缀里有 `def log10`，我们就得真把它编出来 —— 所以这里把 stdlib 钉在 off：判的是
    # 「没实现的名字 → 转交」那条路，不是前缀。换探针的历史见 `UNDEFINED_CALL_SRC` 的注释。
    set_mode("new", "ref", extra="stdlib = off\n")
    dll, before = load_and_snapshot("new")
    raw_ref, ret_ref = call_compile(dll, UNDEFINED_CALL_SRC)
    q_ref, prod_ref = show_result(c, "reference（先跑，作对照）", raw_ref, ret_ref)
    show_delta(c, "new", before, "reference ")
    set_mode("new", "ours_with_fallback", extra="stdlib = off\n" + HIR_OPTIONS_ALL)
    raw_fb, ret_fb = call_compile(dll, UNDEFINED_CALL_SRC)
    q_fb, prod_fb = show_result(c, "ours_with_fallback（log10）", raw_fb, ret_fb)
    rows, recs = show_delta(c, "new", before, "fallback ")
    row = rows[-1] if rows else {}
    seq = row.get("seq", "")
    errs = [r for r in error_records(recs) if r["seq"] == seq]   # 只认**这一次**调用的行
    kinds = [r["kv"].get("kind") for r in errs]
    details = " ".join(r["kv"].get("detail", "") for r in errs)
    c.fact("impl", row.get("impl"))
    c.fact("error_kinds", kinds)
    c.check("reference_ok", q_ref[3] == 0 and prod_ref is not None, f"err_len={q_ref[3]}")
    c.check("fallback_err_len_zero", q_fb[3] == 0, f"err_len={q_fb[3]}")
    c.check("fallback_product_equals_reference", prod_fb is not None and prod_fb == prod_ref,
            f"参考长度 {None if prod_ref is None else len(prod_ref)}"
            f" / 回退长度 {None if prod_fb is None else len(prod_fb)}")
    c.check("manifest_impl_fallback", row.get("impl") == "fallback", f"impl={last_impl(rows)}")
    c.check("log_impl_fallback",
            bool(find_log([r for r in recs if r["seq"] == seq], "impl",
                          impl="fallback", mode="ours_with_fallback")))
    c.check("log_kind_unsupported_construct", kinds == ["UnsupportedConstruct"],
            f"kind={kinds}（判成 UserError 就不会转交）")
    c.check("log_detail_undefined_function", "未定义的函数" in details, repr(details))


def case_user_syntax_err(c):
    """真语法错 + ours_with_fallback → `UserError`、**不转交**（`undefined-call` 的对照）。

    两条成对才成判据：同一个模式（ours_with_fallback）下，「未实现的构造」要转交、「用户的
    源码错」不转交。只判一边分不清两种坏法 —— 永远转交（回退率的分母被用户错灌满）与
    永远不转交（游戏里所有未实现的构造直接报错）。
    """
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    set_mode("new", "ours_with_fallback")
    dll, before = load_and_snapshot("new")
    raw, ret = call_compile(dll, USER_SYNTAX_ERR_SRC)
    q, prod = show_result(c, "user-syntax-err(ours_with_fallback)", raw, ret)
    rows, recs = show_delta(c, "new", before)
    eb = err_bytes(raw)
    row = rows[-1] if rows else {}
    seq = row.get("seq", "")
    recs = [r for r in recs if r["seq"] == seq]         # 只认**这一次**调用的行
    c.fact("err_text", eb.decode("utf-8", "replace"))
    c.check("err_text_user_error",
            eb.startswith(b"ours: ") and b"UserError" in eb
            and b"InternalError" not in eb and b"UnsupportedConstruct" not in eb, repr(eb))
    c.check("err_text_axes", b"parse/" in eb and "第".encode() in eb, repr(eb))
    c.check("manifest_impl_ours_failed", row.get("impl") == "ours_failed",
            f"impl={last_impl(rows)}")
    c.check("no_impl_fallback_log", not find_log(recs, "impl", impl="fallback"),
            f"impl 行：{[r['kv'].get('impl') for r in recs if r['event'] == 'impl']}")
    c.check("log_kind_user_error", bool(find_log(recs, "error", kind="UserError")))
    c.check("no_product", prod is None and q[0] == 0, f"out_len={q[0]}")


def cli_hir_product(source_path, name, switches):
    build_dir = os.path.join(SIMPLEXC, "build")
    stdlib = os.path.join(SIMPLEXC, "corpus", "stdlib_prefix.si")
    out_dir = os.path.join(WORK, "hir-options")
    os.makedirs(out_dir, exist_ok=True)
    blob_path = os.path.join(out_dir, f"{name}.bin")
    command = [os.path.join(build_dir, "simplexc_cli.exe"), "--src", source_path,
               "--stdlib", stdlib, "--objs-dir", os.path.join(build_dir, "objs"),
               "--out", blob_path, "--verbose", *switches]
    log_path = os.path.join(out_dir, f"{name}.log")
    with open(log_path, "wb") as log:
        subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True)
    with (open(blob_path, "rb") as blob,
          open(blob_path + ".entry", encoding="ascii") as entry):
        return blob.read(), int(entry.read(), 16)


def case_hir_options(c):
    """Compare all CLI O2 products with the normal backend in one process."""
    os.environ.pop("TC_OURS_TIMEOUT_MS", None)
    modes = {
        f"mask_{mask:02x}": tuple(key for bit, key in enumerate(HIR_OPTIONS)
                                  if mask & (1 << bit))
        for mask in range(1 << len(HIR_OPTIONS))
    }
    switches = {key: "--" + key.replace("_", "-") for key in HIR_OPTIONS}
    flags = tuple(switches.values())
    cli = {
        name: cli_hir_product(HIR_OPTIONS_SRC, name,
                              tuple(switches[key] for key in enabled))
        for name, enabled in modes.items()
    }
    c.check("fixture_distinguishes_original_sixteen",
            len({cli[f"mask_{mask:02x}"][0] for mask in range(16)}) == 16)
    c.check("fixture_distinguishes_selection_networks_on_four_pass_baseline",
            cli["mask_0f"][0] != cli["mask_1f"][0])
    c.check("fixture_distinguishes_decoder_dispatch_on_four_pass_baseline",
            cli["mask_0f"][0] != cli["mask_2f"][0])
    c.check("fixture_distinguishes_both_passes_from_either_alone",
            cli["mask_3f"][0] not in (cli["mask_1f"][0], cli["mask_2f"][0]))

    testdata = os.path.join(SIMPLEXC, "sema", "testdata")
    strict = os.path.join(testdata, "hir_options_strict.si")
    with open(os.path.join(testdata, "exclusive_buses.si"), "rb") as f:
        bus = f.read()
    anchor = b"if selector == (U2 2) {"
    if bus.count(anchor) != 1:
        raise BuildError("exclusive_buses.si: overlap witness anchor changed")
    overlap_source = bus.replace(anchor, b"if selector != (U2 0) {")
    out_dir = os.path.join(WORK, "hir-options")
    overlap = os.path.join(out_dir, "strict-bus-overlap.si")
    with open(overlap, "wb") as f:
        f.write(overlap_source)
    negatives = {}
    strict_flags = tuple(flag for flag in flags if flag != "--decoder-dispatch")
    fixtures = {"strict_readers": strict, "strict_bus_overlap": overlap}
    for name, path in fixtures.items():
        default = cli_hir_product(path, f"{name}_off", ())
        c.check(f"{name}_hir_identity",
                cli_hir_product(path, f"{name}_hir", strict_flags) == default)
        negatives[name] = cli_hir_product(path, f"{name}_all", flags)
    readers_log = os.path.join(out_dir, "strict_readers_hir.log")
    buses_log = os.path.join(out_dir, "strict_bus_overlap_hir.log")
    with (open(readers_log, encoding="utf-8") as readers,
          open(buses_log, encoding="utf-8") as buses):
        decisions = readers.read().splitlines()
        for key in ("division-demand", "multiply-demand"):
            c.check(f"{key}_unconditional_reader", any(
                line.startswith(f"[{key}]") and "unconditional reader" in line
                for line in decisions))
        c.check("strict_arbitrary_byte_not_folded",
                "[cli] bit broadcasts folded=0" in decisions)
        c.check("strict_overlap_not_simplified",
                "[exclusive-buses] simplified=0" in buses.read())

    with (open(HIR_OPTIONS_SRC, "rb") as f, open(strict, "rb") as negative):
        source, strict_source = f.read(), negative.read()
    zero = cli["mask_00"]
    all_enabled = cli[f"mask_{len(modes) - 1:02x}"]
    invalid_values = ("ON", "on-typo", "true", "", "1", "enabled")
    invalid_ini = "".join(
        f"{key} = {value}\n"
        for key, value in zip(HIR_OPTIONS, invalid_values, strict=True)
    )
    requests = [("missing", "", source, zero)]
    for name, enabled in modes.items():
        config = "".join(
            f"{key} = {'on' if key in enabled else 'off'}\n"
            for key in HIR_OPTIONS
        )
        requests.append((name, config, source, cli[name]))
    requests.extend((
        ("removed", "", source, zero),
        ("all_again", HIR_OPTIONS_ALL, source, all_enabled),
        ("invalid", invalid_ini, source, zero),
        ("strict_readers", HIR_OPTIONS_ALL, strict_source,
         negatives["strict_readers"]),
        ("strict_bus_overlap", HIR_OPTIONS_ALL, overlap_source,
         negatives["strict_bus_overlap"]),
        ("restored", "", source, zero),
    ))

    dll, before = load_and_snapshot("new")
    for name, ini, text, expected in requests:
        set_mode("new", "ours", extra="stdlib = on\nrewrite = off\n" + ini)
        raw, ret = call_compile(dll, text)
        length, blob, entry, err_len, err_ptr = unpack(raw)
        product = product_bytes(raw)
        digest = (hashlib.sha256(product).hexdigest() if product is not None
                  else "missing")
        c.fact(f"{name}_sha256", digest)
        c.check(f"{name}_result",
                ret is None and blob != 0 and err_len == err_ptr == 0)
        c.check(f"{name}_blob", product == expected[0], digest)
        c.check(f"{name}_entry", entry == expected[1], f"{entry:#x}")
        c.check(f"{name}_ownership_and_padding", product is not None
                and struct.unpack_from("<Q", product)[0] == (length | (1 << 62))
                and ctypes.string_at(blob + length, 8) == bytes(8))

    rows, recs = show_delta(c, "new", before)
    c.check("all_requests_adopted", len(rows) == len(requests)
            and all(row.get("impl") == "ours" for row in rows))
    c.check("no_error_log", not error_records(recs))


CASES = OrderedDict([
    ("ours-nosrc", ("空源码 + mode=ours → 壳自己判 InternalError：失败串 + impl=ours_failed + error/impl 两条日志",
                    case_ours_nosrc)),
    ("fallback-nosrc", ("空源码 + ours_with_fallback → 整单转交参考、产物逐字节相同",
                        case_fallback_nosrc)),
    ("ref", ("情形 3：mode=ref → manifest impl=ref + hook.log 的 impl 行（分母）",
             case_ref)),
    ("ours-ok", ("真源码 + mode=ours → 产物是我们的（bit62）、同进程可复现、记账自洽、无 error 行",
                 case_ours_ok)),
    ("hir-options", ("同进程切换四个 HIR 开关并复位，16 种产物及入口与 CLI 相等",
                     case_hir_options)),
    ("refcmp", ("reference 不回归：新壳与改动前的产物逐字节相同", case_refcmp)),
    ("timeout-ours", ("超时：mode=ours + 预算 0 → ours: Timeout / impl=ours_failed",
                      case_timeout_ours)),
    ("timeout-fallback", ("超时：ours_with_fallback + 预算 0 → 转交参考 / impl=fallback",
                          case_timeout_fallback)),
    ("ours-budget-ok", ("对照：同一份源码 + 默认预算 5 s → ours 成功", case_ours_budget_ok)),
    ("user-err", ("用户源码错 → ours: UserError（三轴在串里）、两种模式都不转交、无产物",
                  case_user_err)),
    ("undefined-call", ("未定义的函数（log10）+ ours_with_fallback → 必须转交参考、产物与参考逐字节相同",
                        case_undefined_call)),
    ("user-syntax-err", ("真语法错 + ours_with_fallback → UserError、不转交（上一条的对照）",
                         case_user_syntax_err)),
])


def run_case(name):
    """在本进程里跑一个 case。加载 dll 会清目录，所以一个进程只能跑一个。"""
    title, fn = CASES[name]
    c = Case(name, title)
    c.say(f"== [{name}] {title}")
    try:
        fn(c)
    except Exception as e:                              # 器材本身出错也是「这一条没过」
        c.say(f"  [FAIL] 异常：{type(e).__name__}: {e}")
        c.checks["no_exception"] = False
    bad = [k for k, ok in c.checks.items() if not ok]
    c.say("  → " + ("通过" if c.passed else "失败：" + "、".join(bad)))
    return c


def _child_env():
    env = os.environ.copy()
    env["PYTHONIOENCODING"] = "utf-8"                   # 控制台是 GBK，子进程输出按 UTF-8 回来
    env.pop("TC_OURS_TIMEOUT_MS", None)                 # 由 case 自己决定，别从调用者继承
    return env


def run_all(only=None, *, verbose=False, timeout=CASE_TIMEOUT):
    """跑一整套（或 only 指定的几个）。返回结构化结果，供 check.py 或人读摘要使用。"""
    names = list(CASES) if not only else list(only)
    unknown = [n for n in names if n not in CASES]
    if unknown:
        raise KeyError(f"未知 case：{'、'.join(unknown)}（可用：{'、'.join(CASES)}）")
    t0 = time.perf_counter()
    res = {"schema": 1, "workdir": WORK, "seconds": 0.0, "ok": False,
           "build": None, "cases": [], "failed": [], "skipped": []}
    try:
        b = build(verbose=verbose, with_cli="hir-options" in names)
    except BuildError as e:
        res["build"] = {"ok": False, "error": str(e)}
        res["skipped"] = names
        res["seconds"] = round(time.perf_counter() - t0, 3)
        if verbose:
            print(f"构建失败：{e}", flush=True)
        return res
    res["build"] = b
    if not b["ok"]:
        res["skipped"] = names                         # dll 编不出来 → 全部没法跑
        res["seconds"] = round(time.perf_counter() - t0, 3)
        return res

    try:
        os.makedirs(RESULT_DIR, exist_ok=True)
    except OSError as e:
        raise BuildError(f"建不了 case 结果目录 {RESULT_DIR}：{e}") from e
    for name in names:
        path = os.path.join(RESULT_DIR, name + ".json")
        try:
            os.remove(path)
        except FileNotFoundError:
            pass                        # 第一轮跑本来就没有它 —— 这不是失败，别报
        except OSError as e:
            # 权限/占用这类删不掉的：不能默默往下跑（下一行读到的会是上一轮的旧结果）
            raise BuildError(f"删不了上一轮的 case 结果 {path}：{e}") from e
        cmd = [sys.executable, os.path.abspath(__file__), "--child", name, "--result", path]
        t1 = time.perf_counter()
        rc, out = None, ""
        try:
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True,
                                  encoding="utf-8", errors="replace", timeout=timeout,
                                  env=_child_env())
            rc = proc.returncode
            out = ((proc.stdout or "") + (proc.stderr or "")).strip()
        except subprocess.TimeoutExpired:
            out = f"case {name} 超时（{timeout:.0f} s）"
        entry = {"name": name, "title": CASES[name][0], "rc": rc,
                 "seconds": round(time.perf_counter() - t1, 3),
                 "passed": False, "checks": {}, "facts": {}, "output_tail": []}
        if rc == 0 and os.path.isfile(path):
            try:
                with open(path, encoding="utf-8") as f:
                    got = json.load(f)
                entry.update({"passed": bool(got["passed"]), "checks": got["checks"],
                              "facts": got["facts"]})
            except (OSError, ValueError, KeyError) as e:
                out += f"\n读不到 case 结果 {path}：{e}"
        entry["output_tail"] = out.splitlines()[-30:]
        if verbose and out:
            print(out, flush=True)
        if verbose:
            verdict = "通过" if entry["passed"] else "失败"
            print(f"  子进程 rc={rc}  {entry['seconds']:.2f}s  → {verdict}", flush=True)
        res["cases"].append(entry)
    failed = [c["name"] for c in res["cases"] if not c["passed"]]
    res["failed"] = failed
    res["ok"] = bool(res["cases"]) and not failed
    res["seconds"] = round(time.perf_counter() - t0, 3)
    return res


# ---- CLI ----------------------------------------------------------------
def _dump(path, payload):
    """只落盘不打印 —— 子进程要静默（它的输出会被父进程当摘要收走）。"""
    out_dir = os.path.dirname(os.path.abspath(path))
    try:
        os.makedirs(out_dir, exist_ok=True)
    except OSError as e:
        raise BuildError(f"建不了 {out_dir}：{e}") from e
    try:
        with open(path, "w", encoding="utf-8") as f:
            json.dump(payload, f, ensure_ascii=False, indent=2)
    except OSError as e:
        raise BuildError(f"写不了 {path}：{e}") from e


def _write_json(path, payload):
    _dump(path, payload)
    print(f"JSON → {path}")


def main(argv=None):
    utf8_stdout()
    ap = argparse.ArgumentParser(
        description="壳的离线判据：失败/回退/超时 + reference 不回归（工作目录 tmp/hook_offline/）")
    ap.add_argument("--list", action="store_true", help="列出 case 名")
    ap.add_argument("--case", default=None, help="只跑一个 case（本进程内）")
    ap.add_argument("--json", default=None, help="把结构化结果写到这个 JSON")
    ap.add_argument("--timeout", type=float, default=CASE_TIMEOUT, help="单个 case 子进程的超时秒数")
    ap.add_argument("--child", default=None, help=argparse.SUPPRESS)     # run_all 内部用
    ap.add_argument("--result", default=None, help=argparse.SUPPRESS)
    args = ap.parse_args(argv)

    if args.list:
        for name, (title, _fn) in CASES.items():
            print(f"{name:<16} {title}")
        return 0

    if args.child:
        c = run_case(args.child)
        if args.result:
            _dump(args.result, c.to_dict())
        return 0 if c.passed else 1

    if args.case:
        if args.case not in CASES:
            print(f"未知 case：{args.case}（可用：{'、'.join(CASES)}）", file=sys.stderr)
            return 2
        try:
            b = build(verbose=True, with_cli=args.case == "hir-options")
        except BuildError as e:
            print(f"构建失败：{e}", file=sys.stderr)
            return 1
        if not b["ok"]:
            print("dll 编译失败，判据跑不了", file=sys.stderr)
            return 1
        c = run_case(args.case)
        if args.json:
            _write_json(args.json, c.to_dict())
        return 0 if c.passed else 1

    res = run_all(verbose=True, timeout=args.timeout)
    n_ok = sum(1 for c in res["cases"] if c["passed"])
    print(f"\n{len(CASES)} 个 case：{n_ok} 通过 · {len(res['failed'])} 失败 · "
          f"{len(res['skipped'])} 未跑（构建/编译失败）  用时 {res['seconds']:.2f}s")
    if res["failed"]:
        print("失败：" + "、".join(res["failed"]))
    b = res["build"]
    if b.get("error") or not b.get("ok"):
        print("构建：" + (b.get("error") or f"rc={b.get('rc')}"))
    else:
        print(f"构建：rc={b.get('rc')}（{b.get('seconds')}s）")     # 每个 variant 一项，全 0 才算过
    baseline_differs = b.get("baseline_differs")
    if baseline_differs is not None and not baseline_differs:
        print(f"⚠ 工作区壳与 {BASELINE_REF} 的 compile_hook.c 同源 → refcmp 是自比")
    if args.json:
        _write_json(args.json, res)
    return 0 if res["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
