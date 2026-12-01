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

需要 GCC 14+ 的 `g++` / `cmake` / `ninja` 在 PATH 上，以及 `simplexc/.deps/llvm/`
（头 + 自造 MinGW 导入库，不进 git；没有就先 `python simplexc/tools/fetch_llvm.py`，
落点可用 `TC_LLVM_DIR` 覆盖）。
产物全部落在 `simplexc/build/`，两条路径写法上的硬要求（为什么产物得与基线逐字节相同）
见 `simplexc/tools/build.py` 头部与 `simplexc/CMakeLists.txt` 里对应小节的注释。

CMake 是构建定义的**唯一**出处（目标 / 源文件表 / flags 都在 `simplexc/CMakeLists.txt`，
presets 与它同目录；`cmake/` 下的共享模块与 toolchain 留在仓库根），`build.py` 只是它的一层薄壳：
无 `build/cmake/CMakeCache.txt` 时 configure，再 `cmake --build --target <目标>`。两条等价：

    python simplexc/tools/build.py [目标 …]        # 默认 all（= CMake 的 ALL 组）
    cd simplexc && cmake --preset mingw && cmake --build --preset mingw    # 中间文件在 build/cmake，产物仍在 build/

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

## 接口与设计

- **接口冻结版 1.4**：`docs/specs/2026-10-15-simplexc-interfaces.md`（改它 = 改契约，要登记版本号）
- 主设计：`docs/specs/2026-10-15-simplex-llvm-compiler-design.md`
- 当前里程碑：M0 语料 / M1 spike / M2 差分宿主 / M3（宿主面，Python 原型）已完成；
  前端 + Lowering 的 **C++ 产品版未开始（M4.5，M5 之前完成）** —— 详见 `docs/status.md`
