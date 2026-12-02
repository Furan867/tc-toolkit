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

先前固定宿主条件下，单开按需除法实机四对配对中位数为 +3.71%，B 臂约 48.73 Mtick/s。[原始验收](notes/2026-12-01-rv32im-division-live-ab.md)。本次无按键控制条件重新校准，初始三轮及渲染分核批前两轮未通过稳态门，总组合吞吐待测。不要用先前单因素或旧组合的百分比给本次四开定成绩。

- rand-1 首访在私有 PID 39816 验明 16 个元件及实际 JIT。用实机保存的同一 SI 复编，四开和四关的 blob、入口、stubs 均逐字节相同。SDK 双通道绑定失败，实际首拍输出和吞吐待验。`38d78f89` 正用已有数据定位原因。[首访收据](../tmp/shared-run/high-concurrency/noncpu-live/ref-01/repro.md) · [四开复编](../tmp/shared-run/high-concurrency/noncpu-live/first-si-check-oFJcDe/verified.sha256)
- rand-1 在 09:02 UTC 释放实机。`c7fb3e5b` 已获独占租约，用同请求 SI、RAM 和实际加载字节检查 `2961754` 的 RV32IM 原序／四开对照。先前单线程和渲染分核批各有失效基线，保留原样。[采样与复算](../tmp/shared-run/high-concurrency/release-live/)

## 独立发射器

S1 与共用模型已离线贯通。可重建四族投影 464/692 条；最大混合回放 545 条重发射、89 条空动作、58 条沿用原块。整请求离线回退与下一请求恢复通过。旧档缺 RV32IM／Counter 的 692／53 个原生下标。严格同请求顺序、整板原 run 调用归零与实际采纳仍待验；首停拍提交和 refresh 必须保留。[整板回放](../simplexc/tools/splice_rv32im_families.md) · [原生顺序](notes/2026-12-01-emission-order/README.md)。
