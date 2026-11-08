<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**游戏内 hook / 控制基础设施**（不抢前台、不猜地址、可停用）。
设计 `docs/specs/2026-11-08-game-hook-control-infrastructure.md`（v2，已提交 `8a9680f`）。

## 已落地

- 设计 v2：`native/loader` 注入、`native/agent` 业务壳、`native/forward` 通用 hook 机制、
  `libs/game_ipc` transport；明确 `compile.dll` 转发层独立，不做 `game_engine` 代理。
- `libs/game_ipc.py`：帧编解码、request id、版本、超时/断线/busy/协议不匹配；真管道与
  socketpair 离线用例 34 条通过（`python -m unittest libs/test_game_ipc.py`）。
- `native/loader`：`--exe` / `--pid` 注入；注入后按目标模块基址 + 本地导出 RVA 远端调用
  `agent_start`，`--inject-only` 可只注入；专用空目标 `tc_test_target` 已跑通两条路径。
- `native/agent`：`DllMain` 只存 `HINSTANCE` / `DisableThreadLibraryCalls` / 清全局；
  `agent_start` 读 `agent.profile`、解析 target 表、按 EXE 画像校验后安装三个观察 hook、
  写面包屑并起本地 ping/status 管道；detour 把命中写入 capture ring；IPC `capture.read` 已能取快照。
  `status` 返回 profile/RVA/prologue/hookable/hooks。
- `native/CMakeLists.txt`：C11 + `-Wall -Werror`，产物 `native/build/`；`tc_loader --help` rc=0，
  `tc_agent.dll` 导出 `agent_start/agent_stop`。
- `native/forward/hook.[ch]`：通用 inline hook 机制（5 字节 rel32 → 近地址 stub → 绝对跳），
  `tc_hook_test` 离线通过。
- `native/forward/ring.[ch]`：有界记录环（drop-oldest、seq/gap/truncated），`tc_ring_test` 通过。
- `compat/agent_profiles/91b60117….json`：当前构建的 `parse_state`/`preorder`/`jit` RVA 与
  prologue；`python tools/agent_profile.py --check` 通过。`preorder` 取 `process_request` 直接调用的
  `preorder__modelZsimulationZpreorder_u8749`（不是 compile_thread/u31266 重载）。

## 当前

- 分支 `feat/game-hook-control`；设计已在 main。
- pump target 用 `game_engine!igInvisibleButton`（`igEnd` 是 jmp thunk，不可 hook），
  pump 主线程队列已就位（post/tick），`call` 已接 `sim_do`；
  G0 用 `TC_AGENT_HOOKS=pump` 单装验证：3 s 内 319 次命中、同一线程、
  `dropped=0/truncated=0`，游戏未崩；最小化 2 s 仍命中 220 次，恢复后继续增长，游戏稳定。
  默认四 hook 真机也稳定：2 s 内 448 条 capture（`parse_state` 63、`preorder` 1），`jit` 尚未触发。
- `hook.disable` 真机验证：disable 后 `last_seq` 停在 448，`hooks_enabled=false`，游戏稳定；
  `hook.install` 可 re-arm，status 回 `hooks_enabled=true`（空闲时 capture 未增长，未证明恢复采样）。
- `capture.read` 真机落盘：`tmp/agent/<pid>_<starttime>/capture.jsonl` 共 448 行，
  首行 `parse_state`、次行 `preorder`。
- 还没有：pump 失焦行为（窗口未最小化时切走）与 `jit` 真机命中；
  `simctl` 仍是默认控制路径。
- 设计开放问题：Steam 启动下 loader 做父进程、pump 挂点、`preorder`/`parse_state`/`jit` 签名、
  prologue 可搬移性、单 owner 管道。未验证前不承诺真机控制。

## 下一步

- 把 `tools/agent_profile.py` 生成的 target 表接进 agent：profile 校验 + hook.install。
- 先 `preorder`/`parse_state`，再做 pump；每步先 G0/G1。
- capture 的 ring 落盘/agent 策略还没接。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）；真机对比 ETW vs
  suspend 仍可做。设计 `docs/specs/2026-11-01-hotspot-profiler-design.md`。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：已审出过时路径/解析问题，等 hook 基础设施稳定后再重写。
