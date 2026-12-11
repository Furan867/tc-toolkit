# tools/

用户敲的命令。**这里不放库**——被复用的实现去 `libs/` 或 `services/`。

| 位置 | 是什么 |
|---|---|
| `perf_opt/` | 转发层的用户入口（构建 / 部署 / 配置 / 编译后优化） |
| `freq/` | 主频测量包（`watch_freq` / `read_freq` / `bench_rewrite` 的实现） |
| `decompile/` | 逆向脚本（零产品依赖，不参与依赖规则） |
| `watch_freq.py` | 产品入口：被动监听主频 |
| `read_freq.py` | 服务壳：读一次当前主频（hotspot 也从命令行调它） |
| `bench_rewrite.py` / `check_shift_equiv.py` | 实验脚本，不是产品 |
| `try_compile_dll.py` | 离线加载 `compile.dll` 调 `compile()`（`simplexc/tools/` 与 `perf_opt` 用它） |
| `circuit_graph.py` | M2 入口：`report`（归档 → `graph.json` + 离线 `index.html`）/ `inspect`（按节点、网、`.si` 行号查） |
| `agent_cli.py` | 驱动游戏进程内的 agent：`ping` / `status` / `call <target> [--args 1,0]` / `capture-read`（管道协议见 `libs/game_ipc.py`） |
| [`resident_board_control/`](resident_board_control/README.md) | SDK 私有实机测试：生成独立计数器板，取得新板编译/JIT，按同一负载跑 A/B 并离线复算 |

**新增工具的判据**：它会不会被别的工具 import？会 → 实现放 `libs/` 或 `services/`，这里只留入口。
