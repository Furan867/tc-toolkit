<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。按[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)核任务、证据和授权再续接。

## 决策与执行停点

- 两小时窗口（2026-12-01 15:17–17:17 UTC）已结束，项目未结束。`main@03d4506` 是已提交的**离线开发检查点**。已有单候选实机收益，尚非默认性能交付。目标仍是在默认语义下尽可能提高通用电路的实际仿真吞吐；RV32IM-11-19 的 100 MHz 是阶段检查点，另验代表性非 CPU 电路。既有技术设计和验收契约不变；未决定替换优化算法。
- 用户已恢复 `openai-api/gpt-6.2-sol:xhigh` 子代理和高并发授权。常驻私有游戏控制由子代理负责，主程验收并汇报关键节点。先验首次开板、切到另一板再切回是否产生新请求并采纳产物，再验无按键运行、暂停、复位和同进程基线→候选→基线。旧 `simctl` 留作兼容。
- 封版工作流 `6345b564-c392-47f0-9974-69f5dd4c98d6`（5 项）及 `026c2f0e-5130-402f-b0f2-e386b1e150f3`（2 项）均已结束，整批回执已核，无需重新派发。早前测量子任务 `2c25ecaf-9996-4e89-a269-047cb86798e6` 已超时；由主会话接手续测并收尾。持久工作树 `../.wt/tc-toolkit/bench-owner-v2`，结果镜像见[测量目录](../tmp/shared-run/formal-bench-persist/)。恢复实机前须自检私有 PID 和控制锁；退出后未留进程。

## 设计和里程碑进度

- **S1／共用模型：离线已验。** Counter request 4 的原序与按需共用 `PreparedRequest → SemanticGraph → ExecutionPlan → emit_run`，两臂各 383 拍。已核早读晚写、refresh 缓存、父件结算、RAM、首停拍提交和设备效果的固定夹具。候选编译失败、整请求回退与下一请求恢复已离线测试，生产采纳仍待验。[集成验收](../tmp/shared-run/release-final-integration/handoff.md)
- **独立 `mode_run`：部分完成。** `03d4506` 从四份摘要固定的夹具重建 464/692 条替换候选，其他记录保留原版。启动五拍、真实 RAM 262144 拍、诊断 ROM 18 拍均通过；长窗核提交点、PC/取指/下一 PC、32 寄存器、七区摘要，故障 #210 在第 0 拍检出。另一次扩大 RAM/状态/总线投影替换 545/692 条，余 147 条原版；两次是不同范围的证据，不能当整板完成率。原生绑定确认 656/692 个动作的本地端口角色，尚缺整板原生序列和真实采用。[重建入口](../simplexc/tools/splice_rv32im_families.md) · [四族复跑](../tmp/shared-run/final-delivery/repro-URQ0a8/) · [扩大组合](../tmp/shared-run/lead-family-review/ram-prefix-recheck/464/) · [原生绑定](../tmp/shared-run/release-native/handoff.md)
- **首轮优化：局部实现及省工取证。** 按需、同守卫专门化和有界小范围搜索已入主线。全图需求传播和多条件联合搜索尚未实现完整。固定 SI/O2 的 `--division-demand` 把目标除法 `262144→0`、诊断 `18→11`，无条件读者时 `18→18` 且产物字节相同。它与 HIR 符号位广播折叠均默认关闭。计数和离线计时不作实机收益。[机器码核验](../tmp/shared-run/release-clean/result.md) · [成本反例](notes/2026-12-01-demand-plan-search.md)
- **B1 / 按需除法实机：受控验收通过。** `aa-hotcpu19-v1` 按原序长度和入口配出 4/4 对，两项噪声带均 2%。独立 `ab-hotcpu19-v3` 四对均同向，主频／实际拍速率配对中位数均 **+3.71%**，复核当前 JIT 字节。B 绝对中位 48.759 MHz／48.735 Mtick/s。S3 默认收益及非 CPU 实机仍未验；开关不默认开启。S4 未做相对已验默认版的增量测量，跨拍仅取证，`mode_refresh`、完整 SI 未实现。[实机收据](notes/2026-12-01-rv32im-division-live-ab.md) · [分诊](notes/2026-12-01-bench-resume-diagnosis.md)

## 恢复后的两条路径

1. **补代表板与剩余成本证据。** 在授权的私有副本上选择能连续运行的代表性非 CPU 电路，先离线核语义和实际命中，再单独校准和测默认回归。RV32IM 在已验 B 臂上分解剩余每拍代价，保留已冻结配置作参照。符号位折叠与按需除法叠加已通过离线长窗。实验用新鲜 SI，核实际 JIT，不操作正式安装或原档，不抢用户前台。[候选盘点](notes/2026-12-01-post-ab-next-evidence.md) · [正式协议](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md#2-正式性能验收)
2. **发射线先补真实输入。** 构建 `25294874` 的 RV32IM／Counter 旧档缺 692／53 个原生遍历下标；`observed_region` 只供离线投影。用已验 `TCORDER1` 捕获方案，按相应实机授权取得完整同请求数组，再闭合未覆盖动作、共享驱动、状态与外围交接。确保真实采纳、原 run 发射零调用及失败时整请求回退且下一请求无残留。采集、接入和测试均按原授权边界执行。[原生顺序取证](notes/2026-12-01-emission-order/README.md)
