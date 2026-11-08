<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**游戏内 hook / 控制基础设施**（不抢前台、不猜地址、可停用）。
设计 `docs/specs/2026-11-08-game-hook-control-infrastructure.md`（v3：§4 分层、§6.3 停摆、
§7 协议字段、§9 状态口径都已冻结到字段级）。

## 已落地

- 分层：`native/loader` 唯一写目标进程；`native/agent` 业务壳；`native/forward` 转发机制；
  `native/hook` inline hook + capture ring；`libs/game_ipc.py` 帧协议；`compile.dll` 转发层独立。
- 构建：机制库各在自己目录定义一次（`forward/CMakeLists.txt`、`hook/CMakeLists.txt`）；
  simplexc 用 `add_subdirectory(native/forward)` 只引转发机制，**不引** hook/ring。
- `native/loader`：`--exe` 挂起注入 / `--pid` 暂停线程注入；注入后按画像远端调 `agent_start`；
  写 `agent.pipe` / `agent.profile` / 面包屑。
- `native/agent`：`DllMain` 只存 HINSTANCE/关线程通知/清全局；`agent_start` 读画像 → 校验 →
  capture/pump 初始化 → 装 4 个 hook → 写面包屑（真实 `hooks=` 与 `reason=`）→ 起 IPC。
- hook target 表在画像里，只接受名字；prologue 由画像提供，不运行时反汇编。
- `native/hook`：5 字节 rel32 → 近地址 stub → 绝对间接跳；trampoline 原样拷 prologue。
- pump：`game_engine!igInvisibleButton`；单飞 + 在途闸门（preorder 在途时不消费队列）+
  500 ms 停摆（`AGENT_PUMP_STALL_MS` 只定义一处，status 与 call 都问它）；pump 不写 capture。
- `call` 分片等待：等待中途停摆回 `pump_stalled`，不吃满 10 s 的泛化 timeout。
- IPC：10 个 op；管道带 `PIPE_REJECT_REMOTE_CLIENTS` + 仅当前用户 DACL + 客户端 PID/session
  校验；hello 带 `protocol_version`/`max_frame`/`agent_sha`/`agent_build_time`/`game_pid`/
  `game_start_time`/`profile_id`/`state`；版本不符回 `protocol_mismatch` 而不是静默断连。
- 状态三层：进程 `absent|loaded|partial|unsupported`（absent 归客户端，三因可区分）；逐 target
  `ok|unavailable|unsupported`；`call` 侧 `unsupported_target`/`bad_args`/`pump_missing`/
  `pump_stalled`/`busy`/`timeout`。
- `tools/agent_cli.py`：`ping`/`status`/`call`/`capture-read`；自动发现最新实例或 `--pid`。

## 真机证据（game_build_id 25294874，2026-11-08）

- `tc_loader --exe` 三次注入成功；面包屑 `reason=ok hooks=4`；status `state=loaded`，
  四个 hook 全 `ok` 且 `count` 增长；`send_command`/`load_schematic` 报 `unsupported`。
- `agent_sha` 与磁盘 `sha256sum tc_agent.dll` 逐字相同。
- `hook.disable` → `hooks_enabled=false`/`hooks_active=false`；`hook.install` → 恢复 true。
- 菜单里 `pump_ticks=0`、`pump_stalled=true`、`call sim_do` 回 `pump_stalled`（此前是 `timeout`）。

## 未验证 / 下一步

- `call sim_do` 的**成功路径**未验：要游戏进入一个电路关卡，`igInvisibleButton` 才会被调用。
- 面包屑写失败要 disarm 已装 hook（spec §10 已写，代码未做）。
- `agent_build_time` 恒为 0（MinGW 产物的 PE TimeDateStamp 就是 0），stale 判定实际只靠 sha。
- `pi-lens` 在 `native/` 下找不到 `hook.h`（搬目录后它没有 include 索引），那边的 C 诊断不可信；
  真判据只有 `gcc -fsyntax-only`。
- `simctl` 仍是默认控制路径；拓扑模型 / liveness / guard 等稳定后再单独设计。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：等 hook 基础设施稳定后再重写。
