# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。

## 本次交付窗

2026-12-02 08:11:50–10:11:50 UTC。目标是在默认游戏语义下尽可能提高通用电路实机吞吐。RV32IM-11-19 的 100 MHz 是阶段检查点，另验代表性非 CPU 板。用户授权 `openai-api/gpt-6.2-sol:xhigh` 并行开发。私有实机同一时段只交给一名控制者，旧 `simctl` 保留兼容。

## 已合入

- `main@2961754` 提供四项可逐请求选择的 HIR 优化，执行顺序为互斥总线、位复制、按需除法、按需乘法。私有后端的 `[opt]` 键为 `exclusive_buses`、`fold_bit_broadcasts`、`division_demand`、`multiply_demand`，值 `on` 启用。默认四关。16 种组合逐一与 CLI 核对。组合在真实 RAM 262144 拍核对五个提交点、寄存器和七区摘要，另验 18 拍诊断 ROM。见[交付和复跑](../tmp/shared-run/high-concurrency/four-hir/handoff.md)。
- 总线规则在一份真实 SI 自动识别五组。重叠驱动、值版本中途改变、未知使用及停机拍提交均有离线判据。乘法规则在 24 拍诊断中让目标 IMUL 从 24 次降到 4 次，保留严格读者。见[总线](notes/2026-12-02-exclusive-bus-pilot.md)和[乘法](../tmp/shared-run/high-concurrency/hir-multiply/result.md)。
- 同一板的旧组合（四条总线＋位复制）有历史私有实机 +24.82% 记录。当次四臂离线重建复现两个历史端点。八份保存的实机 SI 上，主线 HIR 位复制与旧源码改写的机器码、入口及跳板表逐字节相同。[历史归因](../tmp/shared-run/high-concurrency/bus-factor/README.md) · [八份比对](../tmp/shared-run/high-concurrency-hir-zs5sQW/verified.json)。
- `735bab8` 保存常驻私有游戏的具名 SDK 工具。首开 Sandbox 已核源码、编译和实际 JIT，无按键运行、暂停、复位通过。SDK 模型切板及切回产生新 Board 代际，两次均未观测到新编译或 JIT；此路径尚不足以作为热切换验收。[控制工具](../tools/resident_board_control/README.md) · [私有收据](../tmp/shared-run/resident-board-control/result.md)。

## 实机与活动任务

单开按需除法此前取得四对有效实机结果，配对中位数 +3.71%，B 臂 48.735 Mtick/s。[除法验收](notes/2026-12-01-rv32im-division-live-ab.md)

- RV32IM 四开已实际采纳。私有 PID 62284 加载同请求编译的 `2961754` 产物，入口 `0x58a0`。运行 21.000061 秒推进 1,208,441,071 拍，活动及复位 RAM 核对通过，复位回到 −1。CPU 19 条件下 12 轮基线的尾段波动为 4.81%–12.92%，超过 2% 上限，有效 A/A 为零对，正式提速待测。`6c1dc695` 准备依据逐核负载预注册下一批，在 rand-1 释放后接手。[四开诊断](../tmp/shared-run/high-concurrency/release-live/diagnostic-four-result.json) · [基线](../tmp/shared-run/high-concurrency/release-live/checkpoint.md)
- rand-1 首访在私有 PID 39816 核实 16 个元件和实际 JIT。同一实机 SI 的四开和四关产物相同。首轮 SDK 双通道绑定失败。`28053c2` 改按永久 ID 和连线匹配，7 项测试通过。`b21cd848` 持有下一轮短实机租约，验第 0 至 3 拍、两个输出及复位。[首访](../tmp/shared-run/high-concurrency/noncpu-live/ref-01/repro.md) · [四开复编](../tmp/shared-run/high-concurrency/noncpu-live/first-si-check-oFJcDe/verified.sha256) · [修订入口](../tools/noncpu_rand/README.md)


## 独立发射器

S1 与共用模型已离线贯通。可重建四族投影 464/692 条；最大混合回放 545 条重发射、89 条空动作、58 条沿用原块。整请求离线回退与下一请求恢复通过。旧档缺 RV32IM／Counter 的 692／53 个原生下标。严格同请求顺序、整板原 run 调用归零与实际采纳仍待验；首停拍提交和 refresh 必须保留。[整板回放](../simplexc/tools/splice_rv32im_families.md) · [原生顺序](notes/2026-12-01-emission-order/README.md)。
