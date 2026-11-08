<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**游戏内 hook / 控制基础设施**（不抢前台、不猜地址、可停用）。
设计 `docs/specs/2026-11-08-game-hook-control-infrastructure.md`（v2，`8a9680f`）。

## 已落地

- 分层：`native/loader` 唯一写目标进程；`native/agent` 业务壳；`native/forward` 通用
  inline hook + ring；`libs/game_ipc.py` 帧协议/请求 id/超时；`compile.dll` 转发层独立。
- `native/loader`：`--exe` 挂起注入 / `--pid` 暂停线程注入；注入后按目标模块基址 + 本地导出
  RVA 远端调 `agent_start`；成功后同目录写 `agent.pipe` / `agent.profile`。
- `native/agent`：`DllMain` 只存 `HINSTANCE` / `DisableThreadLibraryCalls` / 清全局；
  `agent_start` 读画像、校验 EXE 身份、安装可 hook target、起 ping/status/capture IPC。
- hook target 表在画像里，只接受名字：`parse_state`、`preorder`、`jit`、`pump`；
  `sim_do` 是 call 目标，不安装 hook。prologue 由画像提供，不在运行时反汇编。
- `native/forward`：5 字节 rel32 → 近地址 stub → `jmp [rip+0]`；`tc_hook_test` /
  `tc_ring_test` 离线通过。
- `hook.disable` / `hook.install`：只 disarm/re-arm detour，不恢复入口字节；`status` 回
  `hooks_enabled`。
- `pump`：`game_engine!igInvisibleButton`；默认安装；每帧 `agent_pump_tick` 取一条任务；
  pump 本身不写 capture（避免 2000/s 刷满 ring）。
- `call`：IPC 线程 post 到 pump 队列，主线程执行；当前只开放 `sim_do(command, cycle)`；
  `async:true` 走 `call_id` + `call.poll`/`call.cancel`，同步路径保留。
- `capture`：4096 条固定 ring，`capture.read` 返回快照，并截断重写到
  `tmp/agent/<pid>_<starttime>/capture.jsonl`；每行含 `seq/tid/qpc/target/phase/args/result/truncated`。
- `compat/agent_profiles/91b60117….json`：当前构建的 target RVA/prologue；`--check` 通过。

## 真机证据

- 默认四 hook（parse/preorder/jit/pump）稳定；`status` 计数验证 `jit` 真机命中 1 次（parse 445、preorder 2、pump 11）；
  target 逐项 `state=ok/unavailable`，缺 hook 时顶层 `state=partial`；
  status 也带 capture 的 first/last/dropped/truncated。
- pump 单装 3 s 319 次命中、同一线程、`dropped=0/truncated=0`；最小化 2 s 仍命中 220 次，
  恢复后继续增长，游戏稳定。
- `call target=sim_do args=[1,0]` 在默认配置下成功；`args=[0,0]` 也成功；未知 target / 参数个数错误回明确错误码；无 pump 回 `pump_missing`。`async:true` 的 `call_id` 可 `call.poll` 到 done，未取走的调用可 `call.cancel`。
- `agent.stop` 停用观察并 flush，不卸载；`hook.disable` 后 `last_seq` 停在 448，`hooks_active=false`，游戏稳定；`hook.install`
  re-arm 后 status 回 true（空闲时 capture 未增长，未证明恢复采样）。
- `capture.read` 落盘 448 行；首行 parse_state、次行 preorder。

## 未验证 / 下一步

- pump 失焦但未最小化时的调用行为（最小化已验证）。
- `capture` 落盘目前由 `capture.read` 触发截断重写，不是后台周期写；ring 满时旧记录会被
  drop-oldest 覆盖，落盘是最后快照。
- `simctl` 仍是默认控制路径；拓扑模型 / liveness / guard 等基础设施稳定后再单独设计。
- 分支 `feat/game-hook-control` 未推送。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）；真机对比 ETW vs
  suspend 仍可做。设计 `docs/specs/2026-11-01-hotspot-profiler-design.md`。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：已审出过时路径/解析问题，等 hook 基础设施稳定后再重写。
