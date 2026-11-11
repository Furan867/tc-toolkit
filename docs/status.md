<!-- 整体重写，禁止追加。≤80 行。
     一次性结论 → notes/；被复用过的结论 → facts/。具体事实不在这里复制。 -->
# 状态

在追：**游戏内 hook / 控制基础设施**。设计 `docs/specs/2026-11-08-game-hook-control-infrastructure.md`
（2026-11-10 整体重写为「点表 + 能力」模型）。**代码已切换到新架构，等真机验收**。

## 架构（当前）

一个产品 dll = 产品 handler + 设施（`native/agent`）+ 机制（`native/hook`），编译期静态链接。
设施不认识任何游戏函数名，别名只存在于点表。

- 生成物：`points_gen.c` / `thunks_gen.c` ← `tools/gen_points.py` + `tools/signatures.py`（签名手写）
- 设施：`facility.c`（启动/装配/状态）、`dispatch.c`（`tc_dispatch`：调 handler + 还原实参调原函数）、
  `capture.c`（`note_enter`/`note_exit`）、`call.c`（按别名发起，投主线程）、`ipc.c`（协议 v2）

## 已落地

- 六个点：`sim.parse_state` / `sim.preorder` / `sim.jit` / `sim.do` / `sim.gen_source` /
  `frame.tick`。`frame.tick` 是唯一 `TC_POINT_FRAME`，设施自己接管拨 pump，产品不管。
- 三能力 observe / replace / call；运行期只 `enable`/`disable`（翻启用位，不恢复入口字节）。
- `agent_start` 已从「读运行时画像 + `hooks.c` 四个写死 detour」切到 `tc_facility_start` + 点表，
  装上来的 detour 从 4 个变 1 个（帧点）。
- 删掉 `hooks.c` / `profile.c`（合计 -985 行）；`call.c` 重写为按别名；`profile.h` 的宏
  （`IPC_NAME_MAX` 等）落回 `ipc.c`。
- 协议升到 v2：`status.targets[]` → `points[]`，`hook.install/disable` → `points.enable/disable`
  （码 4/5 未变）。
- 工具：`tools/check_hooks.py`（读进程内存，判 `HOOKED`/`CLEAN`/`MISMATCH`）。

## 真机证据（game_build_id 25294874）

- `probe_product.dll` 注入成功：`attach=2`（PENDING）→ `installed=2` → `attached=3`（LIVE），游戏存活。
- `check_hooks.py`：`2 HOOKED，4 CLEAN，0 MISMATCH`。`sim.preorder` 入口是 `E9`（detour 真装），
  `frame.tick` 的原序言与点表逐字节一致。
- handler 一次未命中是菜单界面不调 `preorder`/`parse_state`，不是缺陷。

## 未验证 / 下一步

- **新 `tc_agent.dll` 路径没真机验**：注入时游戏正在终止（`VirtualAllocEx` 拒绝访问）。需重开游戏注入一次，
  看 `pump.ticks` 是否增长——那是「帧点自动接管 → dispatch → handler」唯一的真机判据。
- `replace` 与「同时 replace 两个点」没验，也还没有 replace 产品。
- capture 的真实参数记录没在真机看过一条。
- `call` 的成功路径没验（要进电路关卡，`igInvisibleButton` 才 tick）。
- **构建身份校验是空闸**：点表存 Steam buildid，进程内拿不到该值（`probed=0`）。候选是改存 PE 三元组
  （`SizeOfImage`+`TimeDateStamp`+`CheckSum`），待定。
- `copy_bytes` 是手写值，capture 侧按 `min(copy_bytes, 8*argc)` 取用（超了会读越 `param_block`）。

## 其它线

- **热点分析工具**：已落地（ETW + suspend、四表、函数级归因、HTML 集中）。
- **simplexc**：暂停；判据入口 `python simplexc/tools/check.py`。
- **旧 decompile 工具**：等 hook 基础设施稳定后再重写。
