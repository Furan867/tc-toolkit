# 2026-11-08 补齐 hook 基础设施的设计缺口

状态: 有效

## 起点

`docs/specs/2026-11-08-game-hook-control-infrastructure.md` 的 19 条要求对照代码审计：
做了 11 / 半 6 / 没做 10。缺口集中在三块 —— 构建归属、IPC 安全边界、状态可观测。

## 做了什么

先冻结接口再派活（否则多个写者各发明字段名，客户端与服务端对不上，返工比重写贵）：

- spec §4 改成「每个机制库在自己目录里定义一次」：`forward/CMakeLists.txt` 出 `native_forward`
  （只有 `forward.c`）、`hook/CMakeLists.txt` 出 `native_hook`（`hook.c` + `ring.c`）；
  simplexc 用 `add_subdirectory(native/forward)` 只引转发机制，**不引** hook/ring
- spec §6.3 冻结 500 ms 停摆判据与 preorder 在途闸门 —— **v5 已删除**：闸门（`g_gate` 与 `agent_pump_gate_enter/leave`）全仓无调用者，改成每产品的在途计数（handler + `tc_post` 任务），`stop` 延迟到计数归零
- spec §7 冻结 hello 的九个字段与 `protocol_mismatch` 的回帧形态
- spec §9 冻结三层状态各由谁产出（absent 归客户端）
- spec §10 面包屑改成「装 hook 之后写真实数量」，并写明写失败要 disarm
- 主程手写 `native/agent/pump.h` 的三个声明，让改 `pump.c` 的和改 `ipc.c` 的能并行

然后 5 个 worker 并行，按文件硬分区：`CMakeLists` 只有一个写者，构建目录也只有他能跑，
其余人只许 `gcc -fsyntax-only` 自查 —— 否则两个子代理会同时写 `native/build`。

## 判据

- `compile_hook.dll` 拆库前后 sha 严格相同（`b81fac5f…`）：证明只是定义搬家
- `tc_agent.dll` 里有 `forward_hook_install`/`forward_ring_create`；`compile_hook.dll` 里零个
- 真机（game_build_id 25294874）：面包屑 `reason=ok hooks=4`；status 里四个 hook 全 `ok`
  且 `count` 增长；`send_command`/`load_schematic` 报 `unsupported`（画像里没有）
- 真机：`hook.disable` → `hooks_enabled=false`；`hook.install` → 恢复 true
- `agent_sha` 与磁盘 `sha256sum tc_agent.dll` 逐字相同

## 教训

- 拆库会把 `-O2` 一起丢掉：`forward.c` 从 `-O2` 掉到 `-O0` 后 `compile_hook.dll` 的 sha 必变。
  「sha 不变」这条判据当场抓到了，做法是在 simplexc 侧只为 `-O2` 保留 `simplexc_flags`
- 子代理会自创接口去满足自己的调用点（凭空写了个 `pump_error()`）；派活时要把
  「不许新增接口、头文件归主程」写死
- 子代理会为跑一条它拿不到的判据去 `find` 全盘找工具，30 分钟就这么没了；
  派活时要写明「这个工具你拿不到，跳过并说明」，并且给时间盒
- `python libs/<script>.py` 在这个仓里一直是坏的（`sys.path[0]` 变成 `libs/`，只有 `-m` 能用），
  而 `docs/map.md` 写的正是坏的那条
- 判据里的符号名要先确认归属：`compile_hook.dll` 里本来就有 `hook_paths_init`（compile 壳的），
  拿「`hook_` 计数 = 0」当判据会直接失效，真正的判据是 `forward_hook_*` / `forward_ring_*`

## 未完成

- `call sim_do` 真机未验：游戏停在菜单时 `pump_ticks=0`，`igInvisibleButton` 不被调用，
  只能拿到 `call` 超时。要验必须先进一个电路关卡
- 真机发现「从未 tick」被当成「没停摆」：`agent_pump_init` 现已把起点记成刚 tick 过，
  但这条改动还没在真机上复验（重验也要再开一次游戏）
- 面包屑写失败要 disarm 已装 hook：spec 已写，代码未做
- `agent_build_time` 恒为 0（MinGW 产物的 PE TimeDateStamp 就是 0），stale 判定实际只靠 sha
