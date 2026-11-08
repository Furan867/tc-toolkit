# native/

C 侧代码。**按子目录分层，依赖方向单向**（`agent/` 与 `loader/` 是另一条线，见下面单独一节）：

| 目录 | 是什么 | 依赖 |
|---|---|---|
| `forward/` | 转发**机制**：在自身模块旁找原实现、调用编号、捕获落盘、追加日志、SHA-256、读配置、加载时清理 | 只有 Windows API |
| `compile/` | compile **服务**：Result 形状、锚点、manifest、处理器注册表、`DllMain`、导出函数 | `forward` |
| `backend/` | **实现**：`simplexc.c`（进程内调 C++ 核心）、`ref.c`（转交真实 dll） | `forward` + `backend.h` |

**规则**（违反就是分层破了）：

- `forward/` 里不许出现 `compile` / `simplexc` / `opt.ini` / `tmp/` / `data/` —— 路径与配置全由壳经 `forward_init` 注入。
- `simplexc_core.h` 只许被 `backend/simplexc.c` include。
- 一个 dll 只有一个 `DllMain`，它在 `compile/`。
- 构建定义在 `simplexc/CMakeLists.txt`（要链 C++ 核心与 LLVM-C）；`native_forward` 是 `STATIC`，将来每个转发壳各链一份。

将来要转发别的 dll（例如 `game_engine`）时：**加一个壳目录**（如 `native/game_engine/`），链 `native_forward`，业务差异只写在那个壳里。

## `agent/` 与 `loader/`（v1 骨架）

另一条线：给外部工具一条进程内通道（设计 `docs/specs/2026-11-08-game-hook-control-infrastructure.md` §5.3 / §6）。现在有初始化契约、注入、远端 `agent_start` 与一个专用测试目标；没有 hook / pump / capture / IPC。

| 目录 | 产物 | 是什么 |
|---|---|---|
| `agent/` | `tc_agent.dll` | 游戏进程内的壳。`DllMain` 只做三件事（存 `HINSTANCE`、`DisableThreadLibraryCalls`、清全局）；初始化出口是 `agent_start(const char* cfg)` 与 `agent_stop()`。v1 的 `cfg` 是面包屑的完整路径，写一行 `agent_start pid=… tid=… profile=none hooks=0` 就返回。不装 hook、不建线程、不建管道 |
| `loader/` | `tc_loader.exe` | `--exe <游戏 exe>` 或 `--pid <PID>`；注入 `tc_agent.dll` 后从目标模块表取基址、从本地导出表量 `agent_start` RVA，再远端调用它，最后恢复线程。`--inject-only` 只注入；`--cfg <路径>` 指定面包屑文件 |

规则：

- **`loader/` 是 native 侧唯一允许写别的进程 / 改线程上下文的地方**（spec §5.1）；`libs/winmem.py` 保持只读。
- `agent/` 的导入表不许有 `SendInput` / `SetForegroundWindow` / `ShowWindow` / `PostMessage`（spec §10）。
- `agent/` 也是**一个壳**，有它自己的 `DllMain`（与 `compile/` 那个互不相干：一个 dll 一个）。它不链 `native_forward`：v1 没有任何转发/捕获机制要用。
- 构建在 `native/CMakeLists.txt`，C11 + `-Wall -Werror`，产物落 `native/build/`；`cmake --preset mingw` 在 `native/` 里跑。这个文件将来是 native 侧目标的唯一定义处，`simplexc/CMakeLists.txt` 现在仍在自己定义 `native_forward` / `hook`，并过去那次改动不在这条线里。

验收（不需要启动游戏）：

```text
cmake -S native -B native/build -G Ninja -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-mingw-w64devkit.cmake
cmake --build native/build
cmake --build native/build --target tc_test_target            # 专用空目标
native/build/tc_loader.exe --exe native/build/tc_test_target.exe \n    --dll native/build/tc_agent.dll --cfg native/build/test_agent/agent_start.txt
native/build/tc_loader.exe --help                              # rc=0
objdump -p native/build/tc_agent.dll | grep agent_             # agent_start / agent_stop
objdump -p native/build/tc_agent.dll | grep 'DLL Name'         # 只有系统库，无前台/按键 API
```
