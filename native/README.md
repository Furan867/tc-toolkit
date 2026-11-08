# native/

C 侧代码。**按子目录分层，依赖方向单向**（`agent/` 与 `loader/` 是另一条线，见下面单独一节）：

| 目录 | 是什么 | 依赖 |
|---|---|---|
| `forward/` | 转发**机制**：在自身模块旁找原实现、调用编号、捕获落盘、追加日志、SHA-256、读配置、加载时清理 | 只有 Windows API |
| `hook/` | **inline hook 机制**：RVA/trampoline/序言校验（`hook.[ch]`）与记录环（`ring.[ch]`） | 只有 Windows API；只服务 `agent/` |
| `compile/` | compile **服务**：Result 形状、锚点、manifest、处理器注册表、`DllMain`、导出函数 | `forward` |
| `backend/` | **实现**：`simplexc.c`（进程内调 C++ 核心）、`ref.c`（转交真实 dll） | `forward` + `backend.h` |

**规则**（违反就是分层破了）：

- `forward/` 里不许出现 `compile` / `simplexc` / `opt.ini` / `tmp/` / `data/` —— 路径与配置全由壳经 `forward_init` 注入。
- `simplexc_core.h` 只许被 `backend/simplexc.c` include。
- `hook/` 里不许出现 `compile` / `simplexc` / `preorder` 这类业务名（target 表一律在 `agent/`）。
- `forward/` 与 `hook/` 互不 include：`forward.c` 被 simplexc 的编译壳复用，`hook.c`/`ring.c` 只给 agent 用。
- **每个壳各有自己的 `DllMain`**：`compile/` 一个、`agent/` 一个，各自编进不同的 dll。
- 机制库在各自目录里定义一次：`forward/CMakeLists.txt` → `native_forward`，`hook/CMakeLists.txt` → `native_hook`；
  `native/CMakeLists.txt` 与 `simplexc/CMakeLists.txt` 都用 `add_subdirectory` 引入，不再各自写 `add_library`。
  simplexc 只引入 `forward`（编译壳复用转发机制，不背 hook/ring），所以 `compile_hook.dll` 里不会有 `forward_hook_*` / `forward_ring_*`。
- `native_forward` / `native_hook` 都是 `STATIC`，将来每个转发壳各链一份；`simplexc/CMakeLists.txt` 另外链 C++ 核心与 LLVM-C。

将来要转发别的 dll（例如 `game_engine`）时：**加一个壳目录**（如 `native/game_engine/`），链 `native_forward`，业务差异只写在那个壳里。

## `agent/` 与 `loader/`（v1 骨架）

另一条线：给外部工具一条进程内通道（设计 `docs/specs/2026-11-08-game-hook-control-infrastructure.md` §5.3 / §6）。现在有初始化契约、注入、远端 `agent_start`、画像读取与 target 表、本地 ping/status 管道、真实 target hook 安装、捕获 ring、pump 队列、`call` 桥、`capture.jsonl` 落盘与专用测试目标；pump 默认安装，`hook.disable`/`hook.install` 只 disarm/re-arm。

| 目录 | 产物 | 是什么 |
|---|---|---|
| `agent/` | `tc_agent.dll` | 游戏进程内的壳。`DllMain` 只做三件事（存 `HINSTANCE`、`DisableThreadLibraryCalls`、清全局）；`agent_start` 读 cfg 同目录的 `agent.profile` → 解析 target 表 → 写面包屑 → 起本地 ping/status 管道；`agent_stop` 停用。`status` 回 `profile_id`、targets 与已安装 hook 名；画像不可用时报 `profile_error`。按画像安装 `parse_state`/`preorder`/`jit`/`pump` 的观察 hook（detour 只计数、写 capture ring 并转发；pump 不刷 capture）；G0 已过，pump 默认安装，`TC_AGENT_HOOKS=pump` 可单装；pump 队列（IPC 线程 post、主线程 tick 取一条执行）；`call` 当前只开放 `sim_do`，请求必须带 `target` 与 `args`；没有 pump 时回 `pump_missing`；`async:true` 时回 `call_id`，用 `call.poll`/`call.cancel`；pump 里再进 tick 直接返回，避免嵌套；`hook.disable`/`hook.install` 只 disarm/re-arm detour，不恢复入口字节；`agent.stop` 停用观察并 flush，不卸载；`capture.read` 会把快照截断重写到 cfg 同目录的 `capture.jsonl` |
| `agent/profile.[ch]` | （编进 `tc_agent.dll`） | 画像：读 `agent.profile`（内容是画像 JSON 的**绝对路径**）+ 最小 JSON 解析，只取 §6.1 target 表要用的字段（含 `module`、`call_allowed`）。失败只报原因码（`path` / `read` / `json` / `shape`），不猜默认值、不回落 |
| `agent/hooks.[ch]` | （编进 `tc_agent.dll`） | 按 target 表安装观察 hook；基址按 target 的 `module` 取（主模块 `GetModuleHandleA(NULL)`，`game_engine.dll` 按名字），取不到模块就跳过该 target；detour 只计数/写 capture ring 并调 trampoline，不解释参数；安装前用 `VirtualQuery` 拒绝未映射/越界 RVA |
| `agent/capture.[ch]` | （编进 `tc_agent.dll`） | 4096 条固定容量 ring，记录 `{qpc, tid, target_index}`；回调不分配、不阻塞；满环丢最旧（`forward_ring` 计数）；IPC `capture.read` 取不消费快照并写 `capture.jsonl` |
| `loader/` | `tc_loader.exe` | `--exe <游戏 exe>` 或 `--pid <PID>`；注入 `tc_agent.dll` 后从目标模块表取基址、从本地导出表量 `agent_start` RVA，再远端调用它，最后恢复线程。成功后在同目录写 `agent.pipe`；`--inject-only` 只注入；`--cfg <路径>` 指定面包屑文件；`--profile <画像 JSON>` 把它的绝对路径写进 cfg 同目录的 `agent.profile`（agent_start 之前） |

规则：

- **`loader/` 是 native 侧唯一允许写别的进程 / 改线程上下文的地方**（spec §5.1）；`libs/winmem.py` 保持只读。
- `agent/` 的导入表不许有 `SendInput` / `SetForegroundWindow` / `ShowWindow` / `PostMessage`（spec §10）。
- 画像只经 `agent.profile` 进 agent（方向、名字都由 loader 决定）：agent 不自己找 `tmp/` / `data/`，也不在画像不可用时装任何 hook（spec §9「画像未知：不装 hook」，`status` 回 `unsupported` + `profile_error`）。
- `agent/` 是**一个壳**，有它自己的 `DllMain`（与 `compile/` 那个互不相干：两个 dll，各一个）。它链 `native_forward`（转发机制）与 `native_hook`（hook 机制 + 记录环）。
- 构建定义在 `native/CMakeLists.txt`，C11 + `-Wall -Werror`，产物落 `native/build/`；`cmake --preset mingw` 在 `native/` 里跑。`native/` 与 `simplexc/` 都从各子目录里引入同一份机制库定义。

`native/hook/hook.[ch]` 只有 inline hook 机制：目标入口 5 字节 rel32 → 近地址 stub → 绝对跳 detour；trampoline 拷贝画像已核实的 prologue，再绝对跳回 `target+prologue_len`。不做运行时反汇编；prologue 含 RIP 相对/分支就必须由画像判 unavailable。导出型 target 的入口不一定是可搬移的：`igEnd` 是 5 字节 `jmp` 跳板，画像判 `hookable=false`；pump 改用 `igInvisibleButton`（prologue 9 字节、无相对分支），画像判 `hookable=true`。`hookable=false` 的 target 永远不硬装。离线判据 `native/build/tc_hook_test.exe`（自建可执行页，不碰游戏）。

`native/hook/ring.[ch]` 只有**记录环**：容量固定、内存有界、满环丢最旧、seq 由本层发号，载荷是不透明字节（字段含义归 agent，本层不认识）。写方是游戏线程（自旋有上限，抢不到锁就丢这一条并计入 `dropped`，不阻塞回调）；读方是 IPC 线程（可以等），`forward_ring_read` 拷一份不消费的快照。离线判据 `native/build/tc_ring_test.exe`（纯内存，不碰游戏、不装 hook）。

验收（不需要启动游戏）：

```text
cmake -S native -B native/build -G Ninja -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-mingw-w64devkit.cmake
cmake --build native/build
cmake --build native/build --target tc_test_target            # 专用空目标
native/build/tc_loader.exe --exe native/build/tc_test_target.exe \n    --dll native/build/tc_agent.dll --cfg native/build/test_agent/agent_start.txt
native/build/tc_loader.exe --help                              # rc=0，含 --profile
objdump -p native/build/tc_agent.dll | grep agent_             # agent_start / agent_stop
objdump -p native/build/tc_agent.dll | grep 'DLL Name'         # 只有系统库，无前台/按键 API
native/build/tc_hook_test.exe                                  # hook_test OK
cmake --build native/build --target tc_ring_test               # ring 机制离线判据
native/build/tc_ring_test.exe                                  # ring_test OK
# 真机：tc_loader ... 后 request("call", {"target": "sim_do", "args": [1, 0]})
python tools/agent_profile.py --check                          # 画像可复现（含 pump 的 module/RVA/hookable）
```
