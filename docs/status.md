<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。按[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)核任务、证据和授权再续接。

## 决策与执行停点

- 两小时窗口（2026-12-01 15:17–17:17 UTC）已结束，项目未结束。`main@03d4506` 是已提交的**离线开发检查点**。没有有效实机对照，不算性能交付。目标仍是在默认语义下尽可能提高通用电路的实际仿真吞吐；RV32IM-11-19 的 100 MHz 是阶段检查点，另验代表性非 CPU 电路。既有技术设计和验收契约不变；未决定替换优化算法。
- 用户报告 `openai-api` 额度耗尽，当前 Plus 的 6.2 Sol 仅用于主会话。恢复默认由主程直接续做；不向 `openai-api` 派单，也不自动切换其他模型或 provider。历史 `xhigh` 配置保留，只在 provider 恢复且约束允许时使用。
- 封版工作流 `6345b564-c392-47f0-9974-69f5dd4c98d6`（5 项）及 `026c2f0e-5130-402f-b0f2-e386b1e150f3`（2 项）均已结束，整批回执已核，无需重新派发。正式测量最后的独占控制者 `2c25ecaf-9996-4e89-a269-047cb86798e6` 已超时结束。持久工作树 `../.wt/tc-toolkit/bench-owner-v2`，结果镜像见[测量目录](../tmp/shared-run/formal-bench-persist/)。恢复实机前须自检私有 PID 和控制锁；本轮诊断退出后无残留。

## 设计和里程碑进度

- **S1／共用模型：离线已验。** Counter request 4 的原序与按需共用 `PreparedRequest → SemanticGraph → ExecutionPlan → emit_run`，两臂各 383 拍。已核早读晚写、refresh 缓存、父件结算、RAM、首停拍提交和设备效果的固定夹具。候选编译失败、整请求回退与下一请求恢复已离线测试，生产采纳仍待验。[集成验收](../tmp/shared-run/release-final-integration/handoff.md)
- **独立 `mode_run`：部分完成。** `03d4506` 从四份摘要固定的夹具重建 464/692 条替换候选，其他记录保留原版。启动五拍、真实 RAM 262144 拍、诊断 ROM 18 拍均通过；长窗核提交点、PC/取指/下一 PC、32 寄存器、七区摘要，故障 #210 在第 0 拍检出。另一次扩大 RAM/状态/总线投影替换 545/692 条，余 147 条原版；两次是不同范围的证据，不能当整板完成率。原生绑定确认 656/692 个动作的本地端口角色，尚缺整板原生序列和真实采用。[重建入口](../simplexc/tools/splice_rv32im_families.md) · [四族复跑](../tmp/shared-run/final-delivery/repro-URQ0a8/) · [扩大组合](../tmp/shared-run/lead-family-review/ram-prefix-recheck/464/) · [原生绑定](../tmp/shared-run/release-native/handoff.md)
- **首轮优化：局部实现及省工取证。** 按需、同守卫专门化和有界小范围搜索已入主线。全图需求传播和多条件联合搜索尚未实现完整。固定 SI/O2 的 `--division-demand` 把目标除法 `262144→0`、诊断 `18→11`，无条件读者时 `18→18` 且产物字节相同。它与 HIR 符号位广播折叠均默认关闭。计数和离线计时不作实机收益。[机器码核验](../tmp/shared-run/release-clean/result.md) · [成本反例](notes/2026-12-01-demand-plan-search.md)
- **B1／S3／S4：尚未达到性能门槛。** 已运行私有游戏并核部分身份；最新正式同版本对照 A/A 是 0/4 有效配对、12 轮无效（5 轮稳态波动、1 轮停止及 6 轮启动因前台校验），未启动 A/B。S4 已做局部机制与成本探索，未做相对已验默认版的增量测量。跨拍驻留和计算复用仅取证；多拍联合、`mode_refresh` 和完整 SI 生成未实现。[基线结果](../tmp/shared-run/formal-bench-persist/aa-default/aa-result.json)。固定主导线程后两次诊断过稳态门；新批 `aa-hotcpu19-v1` 已开测，勿与旧批混算。[诊断](notes/2026-12-01-bench-resume-diagnosis.md)

## 恢复后的两条路径

1. **先恢复可判分的吞吐测量。** 用户已授权自行正式测量，沿用私有副本、唯一控制者、身份校验和持久证据；不操作正式安装或原档，不绕过前台校验。续跑独立预注册的 `aa-hotcpu19-v1`，自然前台、主导线程条件及原稳态判据不变，取得四对有效 A/A。达标后先测已离线验过的按需除法，无需等待完整发射器；每轮从当次私有进程的新鲜 SI 重编，保持两臂除开关外同配置。只有配对两读数均过各自噪声带并完成代表板回归，才报告收益或考虑默认开启。[候选交接](../tmp/shared-run/lead-family-review/div-ab/handoff.md) · [正式协议](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md#2-正式性能验收)
2. **发射线先补真实输入。** 构建 `25294874` 的 RV32IM／Counter 旧档缺 692／53 个原生遍历下标；`observed_region` 只供离线投影。用已验 `TCORDER1` 捕获方案，按相应实机授权取得完整同请求数组，再闭合未覆盖动作、共享驱动、状态与外围交接。确保真实采纳、原 run 发射零调用及失败时整请求回退且下一请求无残留。采集、接入和测试均按原授权边界执行。[原生顺序取证](notes/2026-12-01-emission-order/README.md)
