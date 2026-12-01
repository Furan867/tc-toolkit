<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)、[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。顶层负责盲答与自验。待决冲突才上提。

## 全族试点与当前执行

2026-12-01 15:17 UTC 开始两小时开发目标，到 17:17 UTC。用户已批准切片和缓冲先贯通同一套公共发射与验收设施，按实际每批集成记录数、公共阻塞和工时调整粒度，再向其他族推广。真实除法按需计算并行。完整 run、原行为、整请求回退和实机收益沿用里程碑。用户已授权自行进行正式吞吐测量。私有实机由 `e153ded0-a15f-4a87-a3dd-6eb2685024ba` 独占控制。本批到 16:05 UTC，先冻结负载与身份并测四对 A/A，再对已验候选按里程碑测 AB/BA。检查点在该工作树 `tmp/shared-run/formal-aa/checkpoint.md`。[路线复查](notes/2026-12-01-emitter-route-audit.md)

`#99` 工作流 `78042040-2a83-4b7b-b99b-455719769dea`，六个独占工作树在 `../.wt/tc-toolkit/pi-worktree-<运行ID>-s0-0/`。已核模型均为 `openai-api/gpt-6.2-sol:xhigh`。每树第5分钟交 `tmp/shared-run/pilot/checkpoint.md`，第20分钟先留可验提交，此批原截止 15:47 UTC。收单后独立复跑，合并通过部分，保持原截止和验收范围。

| 运行 ID | 工作范围 |
|---|---|
| `d05ea406-e346-49e2-938e-2d7ea5e037b8` | 同请求全族导入、共用图入口、组合 O2 运行与逐记录反例 |
| `c2c89f6c-0798-4987-9a38-8e774f87390e` | 132 条切片的宽度和有符号位号规则 |
| `87a32a38-1f44-486d-a061-a7b87417fd00` | 89 条层级输入缓冲及公共 external_input_nets、read_pin、U3 |
| `49dd3baa-3cd3-490c-9440-fe256270f73f` | 两族共用的端口别名、真实驱动、读者及收尾证据 |
| `b2486528-0826-4ffc-9741-2fd2e697e117` | 共享商余的通用按需实验、真实 RAM 与诊断 ROM 配对 |
| `8bd8ded9-d478-4cb5-97a3-bf46ad29d8ce` | 整板顺序的离线恢复或下一次捕获所需读写契约 |

当前接口决定：缓冲任务负责公共外部输入和宽度，端口适配器确认每一外部多驱动值在消费位置已经结算。投影区域内读者、明确存在的段外读者、已知为空和未知须可区分。`BoundaryReaders.has_out_of_region_readers` 显式阻止影响外部读者的移动，图验证与手工计划同样受限。夹具和两族走同一入口。仅注释动作不能推断为无效果。

## 合入与复跑依据

`#98` 五项已收并复核。切片 `270cbab`、U32 比较移位 `6459af9`、默认关闭 HIR 广播 `a3c3f35` 已集成到本地 main。顶层在 `../.wt/tc-toolkit/lead-family-review` 解决两处冲突并重建。切片首批 50×35、设置互换，字运算 17×10、错误符号/ASR 和 399→400，Counter 两臂各 383 拍及区域旧字节，117 三臂各 39 组、需求规划、专门化与搜索均已过。[主程记录](../tmp/shared-run/lead-family-review/) · [HIR 原样/候选五拍及六组反例](../../.wt/tc-toolkit/lead-family-review/tmp/shared-run/hir-broadcast/lead.log)

顶层从逐拍原始数据复算跨拍取证。原 RAM 的 262144 拍均无商余需求，独立 ROM 缓存 6/11 命中，局部指令 110→217。主程从原始配对表复算同直方图商运算的周期/打乱差值 −0.785/+0.767 ns/拍。正式吞吐待实机 A/A、AB/BA 身份及噪声判据。[复算](../tmp/shared-run/lead-family-review/pure.log) · [计时表](../tmp/shared-run/lead-family-review/cost.md)

RV32IM 归档为 692 条记录，完整原顺序仍缺事件 14 的下标正文。build `25294874`，保留原 refresh，整板默认 100 MHz 为检查点，另验代表性非 CPU。旧 M3 `feat/si-demand-emission@7acc3af` 保持隔离。[归档](../tmp/si-feedback/rv32im-v6-02/request/) · [覆盖](../native/si/run_templates_coverage.md)
