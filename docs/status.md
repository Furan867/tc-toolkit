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

- RV32IM 四开已实际采纳。私有 PID 62284 加载同请求编译的 `2961754` 产物，入口 `0x58a0`。21.000061 秒推进 1,208,441,071 拍，实测 57.54 Mtick/s，RAM 及复位核对通过。CPU 19 的 12 次原序基线均超过 2% 尾段波动上限。`6c1dc695` 于 09:30:28 UTC 接手，按冻结的逐核负载排名选择 CPU 18，重新校准。[四开诊断](../tmp/shared-run/high-concurrency/release-live/diagnostic-four-result.json) · [新批次](../tmp/shared-run/high-concurrency/release-live-core/checkpoint.md)
- rand-1 的实机 SI 四开与四关产物完全相同。`28053c2` 在两轮实机中配对编译与实际 JIT，并绑定两路 32 位信号。第 2、3 拍两路值均等于前一拍的期望，短验收失败，吞吐未采。`48935c7c` 对照同请求 SI 的反馈提交、延迟件缓存和刷新槽。私有存档摘要变化原因待核实。[双通道收据](../tmp/shared-run/high-concurrency/noncpu-live/revision2/ref-02-review.json) · [四开复编](../tmp/shared-run/high-concurrency/noncpu-live/first-si-check-oFJcDe/verified.sha256)

## 独立发射器

S1 与共用模型已离线贯通。可重建四族投影 464/692 条；最大混合回放 545 条重发射、89 条空动作、58 条沿用原块。整请求离线回退与下一请求恢复通过。旧档缺 RV32IM／Counter 的 692／53 个原生下标。严格同请求顺序、整板原 run 调用归零与实际采纳仍待验；首停拍提交和 refresh 必须保留。[整板回放](../simplexc/tools/splice_rv32im_families.md) · [原生顺序](notes/2026-12-01-emission-order/README.md)。
