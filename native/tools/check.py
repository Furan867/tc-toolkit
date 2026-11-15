#!python3
"""一条命令跑 `native/` 的全部**离线**判据（设施 v6 设计 §4）。

步骤表
------
| 名字 | 跑什么 | 判据 |
|---|---|---|
| `build` | `cmake -S native -B <dir> -G Ninja` + `cmake --build <dir>` | rc==0。`-Wall -Werror` 已全局挂着，**告警在编译期就是 error**，所以 rc==0 就等于零警告，不必再抓告警行 |
| `test`  | 七个测试逐个 `cmake --build <dir> --target <name>` 再跑 exe | 全部 rc==0 **且**打出各自的通过标记 |
| `gen`   | `python tools/gen_points.py --check` | rc==0（生成物未漂） |
| `deps`  | `python tools/check_deps.py` + 它的 `--self-test` | 两步都 rc==0：前者判当前树的依赖方向，后者判检查器自己没坏 |
| `lint`  | `gcc` / `g++ -fsyntax-only` 覆盖 `native/` 全部 `.c` 与 `.cc` | 每个文件 rc==0 |

`test` 的七个目标全是 `EXCLUDE_FROM_ALL`（`native/CMakeLists.txt`），默认构建不产出它们 ——
所以必须逐个 `--target` 编，不能指望 `build` 顺带编出来。

为什么 lint 要切 cwd
---------------------
`native/compile_flags.txt` 的 include 是相对 `native/` 写的（`-Ifacility`）—— 不是相对
`compile_flags.txt` 所在目录解析，gcc 只按 cwd 展开 `-I`。在仓库根跑就是
`fatal error: facility.h`。所以 lint 一律 `cwd=native/`，被测文件也传相对路径。

退出码
------
    0 = 没有 FAIL
    1 = 有 FAIL
    2 = 参数错（未知步骤名等）

六个步骤现在都有判据，所以正常情况下不会有 SKIP。SKIP 的语义保留给「注册了但还判不了」的
步骤：它既不是 PASS 也不是 FAIL，不能当通过用。

自验
----
`--self-test` 让一个子进程带上注入开关跑，那一步**永远失败**；它必须让 check.py 以 1 退出 ——
检查器坏掉时最危险的形态是「报绿」，没有自验的检查器等于没有。同时验三件相关的事：
参数错要与非零判据区分开（未知步骤 → 2）、注入只活在带开关的子进程里（不带开关的 `--list`
仍是那六步）、带开关时 `--list` 多出注入的那一行。

用法
----
    python native/tools/check.py                    # 全部步骤
    python native/tools/check.py --list
    python native/tools/check.py --only test --only lint
    python native/tools/check.py --json             # 落 tmp/native-check/last.json
    python native/tools/check.py --json tmp/x.json --build-dir tmp/nb
    python native/tools/check.py --self-test
"""
from __future__ import annotations

import argparse
import contextlib
import datetime
import json
import os
import subprocess
import sys
import time
from collections import OrderedDict
from typing import Any

HERE = os.path.dirname(os.path.abspath(__file__))
NATIVE = os.path.dirname(HERE)
ROOT = os.path.dirname(NATIVE)                      # tc-toolkit/
GEN_POINTS = os.path.join(ROOT, "tools", "gen_points.py")
CHECK_DEPS = os.path.join(ROOT, "tools", "check_deps.py")
COMPILE_FLAGS = os.path.join(NATIVE, "compile_flags.txt")

# `backend/simplexc.c` 要 `simplexc_core.h`（在 `simplexc/shell/`）、`compile/compile_hook.c`
# 要 `backend.h` —— 这两个目录不在 compile_flags.txt 里，因为它们只被那两处 include。
LINT_EXTRA_INCLUDES = ("-Ibackend", "-I../simplexc/shell")

# 七个测试目标 → 它们的通过标记。标记是很强的判据：rc==0 只说明进程正常退出，
# 半途 return 0 的测试也能拿到 rc==0。标记文本见各测试末尾的 puts/printf。
TESTS = OrderedDict([
    ("thunk_abi_test", "ALL PASS"),
    ("call_api_test", "call_api_test: ok"),
    ("ipc_protocol_test", "ipc_protocol_test: ok"),
    ("tc_ring_test", "ring_test OK"),
    ("dispatch_disable_test", "dispatch_disable_test: ok"),
    ("frame_pump_test", "frame_pump_test: ok"),
    ("tc_hook_test", "hook_test OK"),
])

SELFTEST_ENV = "NATIVE_CHECK_SELFTEST"      # 只有自验的子进程带它，注入步骤才注册
SELFTEST_CHILD = bool(os.environ.get(SELFTEST_ENV))
SELFTEST_STEP = "_injected_fail"
STEP_TIMEOUT = 900.0
SCHEMA = 1

NORMAL_STEP_NAMES = ("build", "test", "gen", "deps", "opt", "lint")

STEPS: OrderedDict[str, dict[str, Any]] = OrderedDict()


class CheckError(RuntimeError):
    """这一步跑不起来（缺文件 / 建不了目录 / 读不出产物）—— 由 runner 折成这一步 FAIL。"""


def step(name, title):
    def register(fn):
        STEPS[name] = {"title": title, "run": fn}
        return fn
    return register


# ---- 小工具 -------------------------------------------------------------
def utf8_stdout():
    """控制台是 GBK（chcp 936），中文/→ 会花掉 —— 与 simplexc/tools/check.py 同一处理。"""
    for stream in (sys.stdout, sys.stderr):
        rec = getattr(stream, "reconfigure", None)
        if rec:
            with contextlib.suppress(Exception):
                rec(encoding="utf-8", errors="replace")


def rel(path):
    """输出里一律用相对 tc-toolkit/ 的路径（换机器/换盘符也读得顺）。"""
    try:
        return os.path.relpath(path, ROOT)
    except ValueError:
        return path


def ensure_dir(path):
    try:
        os.makedirs(path, exist_ok=True)
    except OSError as e:
        raise CheckError(f"建不了目录 {rel(path)}：{e}") from e


def exe_path(build_dir, target):
    """测试产物路径。整个 native/ 是 Win32 代码，产物只可能是 `.exe`。"""
    return os.path.join(build_dir, target + (".exe" if os.name == "nt" else ""))


def child_env():
    env = os.environ.copy()
    env["PYTHONIOENCODING"] = "utf-8"       # 子进程输出按 UTF-8 回来，摘要才不是乱码
    env.pop(SELFTEST_ENV, None)             # 自验的注入开关只给它自己那个子进程，别外泄
    return env


def run_cmd(cmd, *, timeout=STEP_TIMEOUT, cwd=ROOT, extra_env=None):
    """跑一条命令，返回 rc / 耗时 / 合并输出。超时与找不到程序都折成「这一步失败」。"""
    env = child_env()
    if extra_env:
        env.update(extra_env)
    t0 = time.perf_counter()
    try:
        proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=timeout, env=env)
    except FileNotFoundError as e:
        return {"rc": None, "seconds": round(time.perf_counter() - t0, 3), "output": str(e),
                "status": "FAIL", "reason": f"找不到程序：{e}"}
    except subprocess.TimeoutExpired:
        return {"rc": None, "seconds": round(time.perf_counter() - t0, 3), "output": "",
                "status": "FAIL", "reason": f"超时（{timeout:.0f} s）"}
    secs = round(time.perf_counter() - t0, 3)
    out = ((proc.stdout or "") + (proc.stderr or "")).strip()
    return {"rc": proc.returncode, "seconds": secs, "output": out,
            "status": "PASS" if proc.returncode == 0 else "FAIL",
            "reason": "" if proc.returncode == 0 else f"rc={proc.returncode}"}


def tail_lines(text, n=40):
    return list((text or "").splitlines())[-n:]


def read_compile_flags():
    """`native/compile_flags.txt` 的选项（clangd 与这里共用同一份，免得两处漂开）。"""
    try:
        with open(COMPILE_FLAGS, encoding="utf-8") as f:
            lines = [ln.strip() for ln in f]
    except OSError as e:
        raise CheckError(f"读不到 {rel(COMPILE_FLAGS)}：{e}") from e
    flags = [ln for ln in lines if ln and not ln.startswith("#")]
    if not flags:
        raise CheckError(f"{rel(COMPILE_FLAGS)} 里没有选项：lint 没有编译参数可依")
    return flags


def source_files(build_dir, suffixes=(".c",)):
    """`native/` 下全部源文件（默认只看 `.c`），跳过构建目录（含旧的 `native/build/`）与 `__pycache__`。

    跳构建目录是因为 `CMakeFiles/*/CompilerIdC/*.c` 是 CMake 的编译器探测源，不是我们的代码；
    `native/build/` 是改造前留下的构建目录，名字不随 `--build-dir` 变，所以按名字再跳一次。
    """
    skip_dirs = {os.path.abspath(build_dir), os.path.join(NATIVE, "build")}
    found: list[str] = []
    for dirpath, dirnames, filenames in os.walk(NATIVE):
        dirnames[:] = sorted(d for d in dirnames
                             if os.path.abspath(os.path.join(dirpath, d)) not in skip_dirs
                             and d != "__pycache__")
        found.extend(os.path.join(dirpath, f) for f in sorted(filenames)
                     if f.endswith(suffixes))
    return found


# ---- 步骤 ---------------------------------------------------------------
@step("build", "cmake configure + build（-Wall -Werror 全局挂：rc==0 即零警告）")
def step_build(ctx):
    """不给 `CMAKE_TOOLCHAIN_FILE`：w64devkit 的 gcc 就在 PATH 上，CMake 自己认出来了。

    真要指定工具链必须写绝对路径 —— CMake 按构建目录解析相对路径，`../cmake/...` 会找错地方。
    """
    d = ctx["build_dir"]
    configure = run_cmd(["cmake", "-S", NATIVE, "-B", d, "-G", "Ninja"])
    if configure["status"] != "PASS":
        return {**configure, "summary": {"phase": "configure", "build_dir": rel(d)}}
    build = run_cmd(["cmake", "--build", d])
    return {**build,
            "output": (configure["output"] + "\n" + build["output"]).strip(),
            "seconds": round(configure["seconds"] + build["seconds"], 3),
            "summary": {"phase": "build", "build_dir": rel(d),
                        "configure_s": configure["seconds"], "build_s": build["seconds"]}}


@step("test", "七个离线测试（逐个 --target 编：都 EXCLUDE_FROM_ALL，不要游戏/参数）")
def step_test(ctx):
    """每个测试独立编、独立跑：一个编不过不影响其它六个继续，失败点看得见。

    cwd 用仓库根：七个测试都不需要游戏进程、不需要 dll，也不该依赖 cwd（实测换目录输出不变）。
    """
    d = ctx["build_dir"]
    lines, summary, failed = [], {}, []
    spent = 0.0
    for target, marker in TESTS.items():
        built = run_cmd(["cmake", "--build", d, "--target", target])
        spent += built["seconds"]
        exe = exe_path(d, target)
        if built["status"] != "PASS":
            failed.append(target)
            summary[target] = "BUILD FAIL"
            lines.append(f"{target:<22} BUILD FAIL rc={built['rc']}  "
                         f"{tail_lines(built['output'], 3)}")
            continue
        if not os.path.exists(exe):
            failed.append(target)
            summary[target] = "缺产物"
            lines.append(f"{target:<22} 缺产物：{rel(exe)}")
            continue
        ran = run_cmd([exe])
        spent += ran["seconds"]
        ok = ran["rc"] == 0 and marker in ran["output"]
        if not ok:
            failed.append(target)
        summary[target] = "PASS" if ok else "FAIL"
        lines.append(f"{target:<22} {'PASS' if ok else 'FAIL'} rc={ran['rc']} "
                     f"{ran['seconds']:.2f}s  {'有标记' if marker in ran['output'] else '缺标记 ' + marker}")
        if not ok:
            lines += [f"  | {ln}" for ln in tail_lines(ran["output"], 10)]
    summary["tests"] = f"{len(TESTS) - len(failed)}/{len(TESTS)}"
    return {"status": "FAIL" if failed else "PASS",
            "rc": 1 if failed else 0, "seconds": round(spent, 3),
            "summary": summary, "output": "\n".join(lines),
            "reason": ("未过：" + "、".join(failed)) if failed else ""}


@step("gen", "生成物未漂（tools/gen_points.py --check 与磁盘逐字节比，时间戳归一化）")
def step_gen(ctx):
    """`gen_points.py --check` 现在真的比对：render 到内存 → 归一化时间戳 → 与磁盘比。

    要读游戏 PE 头才能算出点表（rva / 序言字节），所以缺游戏文件时它报 rc=2 —— 那是
    「跑不起来」不是「漂了」，但在判据里同样不能算通过，照样 FAIL 并把原因带出来。
    """
    if not os.path.exists(GEN_POINTS):
        raise CheckError(f"缺生成器 {rel(GEN_POINTS)}")
    r = run_cmd([sys.executable, GEN_POINTS, "--check"])
    return {**r, "summary": {"generator": rel(GEN_POINTS),
                             "verdict": "未漂" if r["status"] == "PASS" else "有漂移或跑不起来"}}


@step("deps", "目录依赖方向（tools/check_deps.py + 它的 --self-test）")
def step_deps(ctx):
    """两步都跑：先判**当前树**的依赖方向，再判**检查器自己**没坏。

    顺序不能反。`--self-test` 里有一项是「当前工作区必须干净」，所以它单独通过不足以说明
    判据成立 —— 但那两项加起来才排得掉最坏形态：树脏了而检查器恰好什么都没解析出来，
    表现同样是「无违规」。
    """
    if not os.path.exists(CHECK_DEPS):
        raise CheckError(f"缺依赖检查器 {rel(CHECK_DEPS)}")
    check = run_cmd([sys.executable, CHECK_DEPS])
    if check["status"] != "PASS":
        return {**check, "summary": {"phase": "scan", "checker": rel(CHECK_DEPS)}}
    selftest = run_cmd([sys.executable, CHECK_DEPS, "--self-test"])
    combined = "\n".join(part for part in (check["output"], selftest["output"]) if part)
    return {**selftest,
            "output": combined,
            "seconds": round(check["seconds"] + selftest["seconds"], 3),
            "summary": {"checker": rel(CHECK_DEPS),
                        "scan_s": check["seconds"], "self_test_s": selftest["seconds"]}}


@step("opt", "-O2 下导出符号不消失（C++ 转写的静默失败：锚点被优化掉，整个 dll 一个符号都不剩）")
def step_opt(ctx):
    """为什么单列一步：`build` 步用默认优化级别，**查不出这个**。

    `host.cc` 的锚点如果缺 `extern`，C++ 会把它当内部链接，`-O2` 就把它连同入口函数的
    引用一并删掉 —— dll 能编能链，但导出表为空。加载时 loader 拿不到 `tc_facility_main`，
    表现为「注入成功但设施起不来」，而构建全绿。

    这是设计第七节记录的静默失败之一。手工跑一次无法防止回归：下次改 `host.cc` 或链接
    选项时，没人会记得再跑。所以做成判据。
    """
    d = os.path.join(ctx["build_dir"], "opt")
    configure = run_cmd(["cmake", "-S", NATIVE, "-B", d, "-G", "Ninja",
                         "-DCMAKE_C_FLAGS=-O2", "-DCMAKE_CXX_FLAGS=-O2"])
    if configure["status"] != "PASS":
        return {**configure, "summary": {"phase": "configure"}}
    build = run_cmd(["cmake", "--build", d, "--target", "tc_agent", "probe_product"])
    if build["status"] != "PASS":
        return {**build, "summary": {"phase": "build"}}

    want = {os.path.join(d, "tc_agent.dll"): "tc_facility_main",
            os.path.join(d, "probe_product.dll"): "tc_products"}
    missing = []
    for path, symbol in want.items():
        if not os.path.exists(path):
            missing.append(f"{os.path.basename(path)}: 没产出来")
            continue
        r = run_cmd(["objdump", "-p", path])
        if symbol not in r["output"]:
            missing.append(f"{os.path.basename(path)}: 导出表缺 {symbol}")

    out = "\n".join(missing)
    return {"status": "FAIL" if missing else "PASS", "rc": 1 if missing else 0,
            "seconds": round(configure["seconds"] + build["seconds"], 3), "output": out,
            "reason": "; ".join(missing) if missing else "",
            "summary": {"phase": "opt", "checked": len(want), "missing": len(missing)}}


@step("lint", "gcc/g++ -fsyntax-only 覆盖 native/ 全部 .c 与 .cc（cwd=native/，选项来自 compile_flags.txt）")
def step_lint(ctx):
    """`.c` 用 gcc、`.cc` 用 g++：转语言之后只扫 `.c` 等于把刚转的那半边漏掉，而 lint 报绿就
    会被当成「语法都没问题」。`-Wall -Werror` 仍然只有 `build` 步真正带（这里只问语法）。
    """
    flags = read_compile_flags()
    files = [(p, "gcc") for p in source_files(ctx["build_dir"], (".c",))]
    files += [(p, "g++") for p in source_files(ctx["build_dir"], (".cc",))]
    if not files:
        raise CheckError(f"{rel(NATIVE)}/ 下一个源文件都没找到：lint 判据失效")
    failures, lines = [], []
    spent = 0.0
    for path, compiler in files:
        cmd = [compiler, "-fsyntax-only", *flags, *LINT_EXTRA_INCLUDES,
               os.path.relpath(path, NATIVE)]
        r = run_cmd(cmd, cwd=NATIVE)
        spent += r["seconds"]
        if r["status"] != "PASS":
            failures.append(os.path.relpath(path, NATIVE))
            taken = tail_lines(r["output"], 6)
            lines.append(f"{os.path.relpath(path, NATIVE):<34} FAIL rc={r['rc']}")
            lines += [f"  | {ln}" for ln in taken]
    summary = {"files": len(files), "failed": len(failures),
               "flags": " ".join(flags + list(LINT_EXTRA_INCLUDES))}
    return {"status": "FAIL" if failures else "PASS", "rc": 1 if failures else 0,
            "seconds": round(spent, 3),
            "summary": summary, "output": "\n".join(lines),
            "reason": ("语法不合：" + "、".join(failures[:5])) if failures else ""}


if SELFTEST_CHILD:
    @step(SELFTEST_STEP, "自验用：永远失败的一步（只有 --self-test 的子进程注册它）")
    def step_injected_fail(ctx):
        return {"status": "FAIL", "rc": 1, "seconds": 0.0,
                "summary": {"injected": "已知会失败"}, "output": "injected failure\n",
                "reason": "自验注入的断言"}


def _tmp_dir():
    """仓库根要先上 `sys.path` 才能 `import libs.*`。

    补 path 放在函数里而不是模块顶层：项目规范禁 `# noqa`，而顶层先写语句会把 import 挤到
    语句后面（E402）。`import libs.paths as paths` 而不是 `from libs import paths`：
    pi-lens 只按 `libs/__init__.py` 里有没有这个名字判子模块，后者会被报成「未知符号」。
    """
    if ROOT not in sys.path:
        sys.path.insert(0, ROOT)
    import libs.paths as paths

    return str(paths.tmp_dir())


# ---- 汇总与打印 ---------------------------------------------------------
def summary_text(summary):
    return " · ".join(f"{k}={v}" for k, v in summary.items() if v not in (None, ""))


def print_table(results):
    print(f"{'':2}{'步骤':<8} {'状态':<5} {'耗时':>8}  摘要")
    for r in results:
        print(f"  {r['name']:<8} {r['status']:<5} {r['seconds']:>7.2f}s  {summary_text(r['summary'])}")


def print_details(results):
    interesting = [r for r in results if r["status"] != "PASS" and (r["output"] or r["summary"])]
    if not interesting:
        return
    print("\n--- 非 PASS 详情 ---")
    for r in interesting:
        head = r["status"] + (f"：{r['reason']}" if r.get("reason") else "")
        print(f"[{r['name']}] {head}")
        for ln in tail_lines(r["output"], 40):
            print("  " + ln)


def git_info():
    info: dict[str, str | bool | None] = {"head": None, "branch": None, "dirty": None}
    try:
        info["head"] = subprocess.check_output(
            ["git", "-C", ROOT, "rev-parse", "--short", "HEAD"],
            text=True, encoding="utf-8", errors="replace").strip()
        info["branch"] = subprocess.check_output(
            ["git", "-C", ROOT, "rev-parse", "--abbrev-ref", "HEAD"],
            text=True, encoding="utf-8", errors="replace").strip()
        status = subprocess.check_output(
            ["git", "-C", ROOT, "status", "--porcelain", "--untracked-files=no"],
            text=True, encoding="utf-8", errors="replace")
        info["dirty"] = bool(status.strip())
    except (OSError, subprocess.CalledProcessError):
        pass
    return info


def write_json(path, payload):
    path = os.path.abspath(path)
    ensure_dir(os.path.dirname(path))
    try:
        with open(path, "w", encoding="utf-8") as f:
            json.dump(payload, f, ensure_ascii=False, indent=2)
    except (OSError, TypeError, ValueError) as e:
        raise CheckError(f"写不了 {rel(path)}：{e}") from e
    return path


# ---- 自验 ---------------------------------------------------------------
def self_test():
    """验证：注入失败 → rc=1；未知步骤 → rc=2；`--list` 正好是 `NORMAL_STEP_NAMES`、注入不进正常词表。

    四条一起验，缺一条都可能「看着绿其实是坏的」——
    - 失败没被吞掉（rc=1 且报 FAIL）；
    - 参数错与判据失败区分得开（rc=2）；
    - 注入开关本身生效，否则第一条验的只是一个不存在的步骤名；
    - 注入只活在带开关的那个子进程里：不带开关的 `--list` 必须还是那六个。
    """
    script = os.path.abspath(__file__)
    cases = [
        ("注入失败步骤", ["--only", SELFTEST_STEP], {SELFTEST_ENV: "1"}, 1,
         lambda out: "FAIL" in out, "rc=1 且报 FAIL"),
        ("未知步骤名", ["--only", "no_such_step"], {}, 2,
         lambda out: "未知步骤" in out, "rc=2 且报未知步骤"),
        ("--list", ["--list"], {}, 0,
         lambda out: [ln.split()[0] for ln in out.strip().splitlines()]
         == list(NORMAL_STEP_NAMES), "六个步骤、顺序固定、不含注入步骤"),
        ("--list 带注入", ["--list"], {SELFTEST_ENV: "1"}, 0,
         lambda out: [ln.split()[0] for ln in out.strip().splitlines()]
         == [*NORMAL_STEP_NAMES, SELFTEST_STEP], "六个步骤 + 注入步骤"),
    ]
    print(f"自验 · {rel(script)}")
    failures = []
    for name, argv, env, want_rc, check, expectation in cases:
        r = run_cmd([sys.executable, script, *argv], extra_env=env)
        rc = r["rc"]
        ok = rc == want_rc and check(r["output"])
        if not ok:
            failures.append(name)
        print(f"  {name:<14} {'PASS' if ok else 'FAIL'} rc={rc}（期望 {want_rc}，{expectation}）")
        if not ok:
            for ln in tail_lines(r["output"], 12):
                print("    | " + ln)
    total = f"{len(cases) - len(failures)}/{len(cases)}"
    print(f"\n自验：{total}")
    return 0 if not failures else 1


# ---- 入口 ---------------------------------------------------------------
def main(argv=None):
    utf8_stdout()
    ap = argparse.ArgumentParser(
        description="native/ 的离线判据（build / test / gen / deps / opt / lint）")
    ap.add_argument("--list", action="store_true", help="列出步骤名（按默认执行顺序）")
    ap.add_argument("--only", action="append", metavar="NAME",
                    help="只跑这些步骤（可重复；顺序按默认顺序）")
    ap.add_argument("--json", nargs="?", const="", default=None, metavar="PATH",
                    help="把机器可读结果写到这个 JSON（不带参数 → tmp/native-check/last.json）")
    ap.add_argument("--build-dir", default=None, metavar="DIR",
                    help="构建目录（默认 tmp/native-check-build/）")
    ap.add_argument("--self-test", action="store_true",
                    help="只验检查器自己：注入一个已知会失败的步骤，确认非 0 退出")
    args = ap.parse_args(argv)

    if args.self_test:
        return self_test()

    if args.list:
        for name, spec in STEPS.items():
            print(f"{name:<8} {spec['title']}")
        return 0

    names = []
    if args.only:
        unknown = [n for n in args.only if n not in STEPS]
        if unknown:
            print(f"未知步骤：{'、'.join(unknown)}", file=sys.stderr)
            print(f"可用步骤：{'、'.join(STEPS)}（--list 看说明）", file=sys.stderr)
            return 2
        names = [n for n in STEPS if n in set(args.only)]
    else:
        names = list(STEPS)

    tmp = _tmp_dir()
    work = os.path.join(tmp, "native-check")
    default_json = os.path.join(work, "last.json")
    build_dir = os.path.abspath(args.build_dir or os.path.join(tmp, "native-check-build"))
    if args.json == "":
        args.json = default_json

    try:
        ensure_dir(work)
    except CheckError as e:
        print(f"跑不起来：{e}", file=sys.stderr)
        return 2

    info = git_info()
    head = info["head"] or "?"
    dirty = "，工作区有未提交改动" if info["dirty"] else ""
    print(f"native 判据 · tc-toolkit/（HEAD {head}{dirty}）· Python {sys.version.split()[0]} · "
          f"{len(names)} 个步骤")
    print(f"构建目录：{rel(build_dir)}/ · 工作目录：{rel(work)}/\n")

    t0 = time.perf_counter()
    results = []
    for name in names:                      # 一步失败不影响其它步：每步独立跑
        spec = STEPS[name]
        t1 = time.perf_counter()
        try:
            r = spec["run"]({"work": work, "build_dir": build_dir})
        except Exception as e:              # 步骤实现自己炸了 → 这一步 FAIL，别人继续
            r = {"status": "FAIL", "rc": None, "seconds": round(time.perf_counter() - t1, 3),
                 "summary": {"error": f"{type(e).__name__}: {e}"}, "output": "",
                 "reason": f"步骤抛异常：{type(e).__name__}: {e}"}
        r.setdefault("reason", "")
        r.setdefault("summary", {})
        r.setdefault("output", "")
        r.setdefault("rc", None)
        r.setdefault("seconds", round(time.perf_counter() - t1, 3))
        r["name"] = name
        r["title"] = spec["title"]
        results.append(r)

    total = round(time.perf_counter() - t0, 3)
    print_table(results)
    counts = {s: sum(1 for r in results if r["status"] == s) for s in ("PASS", "FAIL", "SKIP")}
    print(f"\n总计 {len(results)} 步：{counts['PASS']} PASS · {counts['FAIL']} FAIL · "
          f"{counts['SKIP']} SKIP   用时 {total:.2f}s")
    if counts["SKIP"]:
        skipped = "、".join(r["name"] for r in results if r["status"] == "SKIP")
        print(f"⚠ SKIP 不算通过也不算失败（这一步还没有判据）：{skipped}")
    print_details(results)

    payload = {
        "schema": SCHEMA,
        "tool": "native/tools/check.py",
        "generated": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "git": info,
        "root": ROOT,
        "build_dir": build_dir,
        "ok": counts["FAIL"] == 0,
        "seconds": total,
        "counts": counts,
        "steps": [{"name": r["name"], "title": r["title"], "status": r["status"],
                   "rc": r["rc"], "seconds": r["seconds"], "summary": r["summary"],
                   "reason": r["reason"], "output_tail": tail_lines(r["output"], 40)}
                  for r in results],
    }
    print()
    if args.json:
        try:
            path = write_json(args.json, payload)
        except CheckError as e:
            print(f"跑完了但没落 JSON：{e}", file=sys.stderr)
            return 2
        print(f"JSON → {rel(path)}")
    else:
        print("（未指定 --json：没有落机器可读结果；加 --json 可留档）")
    return 0 if counts["FAIL"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
