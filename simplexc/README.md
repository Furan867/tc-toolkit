# simplexc

把 Simplex 电路源码编成游戏能 JIT 的 blob（自研替换 `compile.dll`，目标是提升游戏内仿真主频）。
正确性判据：同一份 `.si`，我们的产物与参考产物**逐 tick 状态等价**。

## 目录职责

| 目录 | 负责什么 | 现状 |
|---|---|---|
| `frontend/` | 源码文本 → **无类型 AST**（**C++17**，接口 `frontend/ast.hh`） | C++17 实现（M4.5 已落地） |
| `sema/` | 无类型 AST → **HIR**：名字解析、类型、常量求值、单态化、内建识别（**C++17**） | 已拆出（主设计 §3.2） |
| `codegen/` | **HIR → LLVM IR**（**C++17**）：语义保真映射、内建映射表、pass pipeline | 产品路径（`49568d8` 起） |
| `runtime/` | 路线 B 运行时（编成 COFF，随 blob 装配） | 只有 `rt_min.cc`（spike 用） |
| `assemble/` | COFF → blob | 可用 |
| `shell/` | 壳里新增的那部分 | 只有入口桩与链接探针；选实现/失败转交仍在 `native/compile/compile_hook.c` |
| `cli/` | 离线 CLI（不碰游戏） | `tcblob` / `llvm_prog` / `prog_empty` |
| `tools/` | 语料/判据/宿主脚本 | 见下「判据」 |
| `corpus/` | 98 份语料 + manifest（`ref/` 不进 git） | 已固化 |
| `dossier/` | 语义档案（接口 §9 的实验落地处） | 已有 `ul_access_width.md`（访存宽度实测） |

每个目录一个 README（负责什么 / 现在有什么 / 对外接口在哪 / 怎么用）。

**产品 vs 工具**：产品路径（进 DLL）一律 **C++17** —— `frontend/` / `sema/` / `codegen/` / `runtime/` / `assemble/` /
`shell/` / `cli/`；`tools/` 下的 Python 只做离线工具。M3 期的 Python 原型已于 2026-10-18 删除
（权威清单 = 接口冻结版 §0）。

## 构建

    python simplexc/tools/build.py [all|objs|tcblob|llvm_prog|hook|spike]    # 默认 all

需要 GCC 14+ 的 `g++`、CMake、Ninja 和 [LLVM C API 头及 DLL](#llvm)。
产物全部落在 `simplexc/build/`，两条路径写法上的硬要求（为什么产物得与基线逐字节相同）
见 `simplexc/tools/build.py` 头部与 `simplexc/CMakeLists.txt` 里对应小节的注释。

CMake 是构建定义的**唯一**出处（目标 / 源文件表 / flags 都在 `simplexc/CMakeLists.txt`，
presets 与它同目录；`cmake/` 下的共享模块与 toolchain 留在仓库根），`build.py` 只是它的一层薄壳：
先 configure（以读取当前 `TC_LLVM_DIR`），再 `cmake --build --target <目标>`。两条等价：

    python simplexc/tools/build.py [目标 …]        # 默认 all（= CMake 的 ALL 组）
    cd simplexc && cmake --preset mingw && cmake --build --preset mingw    # 中间文件在 build/cmake，产物仍在 build/

### LLVM

复用已安装或解压的 LLVM：把 `TC_LLVM_DIR` 指向含 `include/llvm-c/Core.h` 和 `bin/LLVM-C.dll` 的安装根，也可放在 `simplexc/.deps/llvm`。无需对齐补丁版本号或另造 MinGW 导入库。

- 自动下载：`python simplexc/tools/fetch_llvm.py`；加 `--tag llvmorg-23.1.3` 可复现已测版本。
- 镜像包：`python simplexc/tools/fetch_llvm.py --archive "D:/Downloads/LLVM-mirror.zip"`，不联网、不用传 `--tag`。
- ZIP 无需额外依赖。`.tar.zst` 用 Python 3.14 自带的解码器；Python 3.13 可装 `python -m pip install zstandard`，不需要 `zstd.exe`。

## 判据

| 判据 | 命令 |
|---|---|
| M0 语料/manifest 一致 | `python simplexc/tools/recompile_corpus.py --check` |
| M2 差分宿主自比对 | `python simplexc/tools/host/selftest.py --src simplexc/corpus/src/006.si --bin simplexc/corpus/ref/006.bin --ticks 3` |
| 产物能在进程内跑一遍 | `simplexc/build/tcblob.exe --obj … --entry __tc_entry --out x.bin --run` |

主设计 §7.5 那条「一条命令跑完全语料差分」还没实现；游戏内部分一律 manual/slow。

### Counter request 4 离线对照

在 Windows 上准备完整的 M1 Counter 归档及离线宿主所需的原厂 `compile_real.dll` 副本。以下命令从仓库根运行。

```sh
python simplexc/tools/build.py simplexc_cli objs
python simplexc/tools/check_counter_archive.py --compiler simplexc --archive <request-dir> --candidate <candidate.si> --work <new-dir>
```

`--candidate` 接受完整 SI。首次自检可传 `<request-dir>/request.si`。候选只有归档的 run 发射段允许变更。`--work` 相对调用者的当前目录解析，必须尚未存在。省略 `--compiler simplexc` 即使用原厂参考路径，参考路径可省略候选。

每侧各以无探针和同一探针执行一次连续 run。判据核对无探针最终提交，以及探针的 383 拍输出、有效性、旧缓存、下拍状态和输入。工作目录保留编译配置与输入摘要、产物及其摘要、最终提交和逐拍记录。

### rand-1 与 byte_lsr 离线验收

在 Windows 上从仓库根运行。`--cli` 指定发布候选，`--flag=--开关名` 每项传一次。参照臂使用同一 CLI 的默认配置。`--objs-dir` 默认取 CLI 同目录的 `objs`，`--stdlib` 默认取工作树的标准库前缀。

```powershell
$main = 'D:/home/code-proj/Agent/proj/tc/tc-toolkit'
$archive = "$main/tmp/shared-run/high-concurrency"
python -B -X utf8 simplexc/tools/check_noncpu_archives.py `
  --cli "$main/simplexc/build/simplexc_cli.exe" `
  --rand-archive "$archive/noncpu-live/revision2/ref-02-controls" `
  --rand-fixture "$archive/noncpu" `
  --host-dll "$main/tmp/bench-sim/rv32im-live-02/game/compile_real.dll" `
  --work tmp/noncpu-release-check `
  --flag=--exclusive-buses --flag=--fold-bit-broadcasts `
  --flag=--division-demand --flag=--multiply-demand
```

`--work` 须为新目录。它保存 `result.json`、每臂的编译命令、诊断、产物及 `host.jsonl`。宿主在 Python 进程内执行离线产物。rand-1 核对归档原厂 JIT、四关和候选的复位、首停拍、反馈提交及刷新前后线值。`byte_lsr` 使用语料 `133.si`，核对八种移位选择和第 2048 拍关卡停机提交。四开的总线命中可查 `byte_lsr/candidate/compile.stderr` 中 `simplified=1` 与 `drivers=8`，及 `result.json` 中的 `blob_changed`。不同开关组合可各用一个新目录运行。

### 逐位运算恢复

CLI 加 `--recover-bit-lanes`，或在自研 DLL 的 `[opt]` 设置 `recover_bit_lanes = on`。默认关闭。

```sh
cmake --build simplexc/build/cmake -j2 --target simplexc_cli hook codegen_selftest
simplexc/build/codegen_selftest.exe
python -B -X utf8 simplexc/tools/check_bit_lanes.py --work tmp/bit-lanes-check
```

随机电路判据逐字节核对整页状态，记录开关两侧的 `.text` 大小。可用 `--seed` 和 `--widths` 另测一组电路。

## 接口与设计

- **接口冻结版 1.4**：`docs/specs/2026-10-15-simplexc-interfaces.md`（改它 = 改契约，要登记版本号）
- 主设计：`docs/specs/2026-10-15-simplex-llvm-compiler-design.md`
- 当前里程碑：M0 语料 / M1 spike / M2 差分宿主 / M3（宿主面，Python 原型）已完成；
  前端 + Lowering 的 **C++ 产品版未开始（M4.5，M5 之前完成）** —— 详见 `docs/status.md`
