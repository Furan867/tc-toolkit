<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

顶层恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。

恢复检查按[本次题面](notes/2026-12-01-recovery-questions.md)先交答案，再由用户或复核者核对判据。

## 当前停点：批量核对 RV32IM 发射规则

- 多组延迟和 RV32IM 五拍验收已合入 `main@24a13b6`。Counter 各过 383 拍，RV32IM 缺 RAM 在首条 run 前拒绝。[复跑](../tmp/shared-run/rv32-batch-ppuyPh/)
- 工作流 `403d7cf8-b830-44a3-9113-910c281af46a` 基于 `24a13b6`，2026-12-01 14:02:44–14:15:44 UTC（精确截止 14:15:44.593）。压缩前均在运行、尚无正式回执。切片参数 `d68a3564-0b6d-4282-8c65-73a613167cb8`、批量对照 `056176e5-20af-48b7-aab2-34a832d5aced`、父子别名 `07adefe5-19de-41fe-9f18-16de93aec7f9`。均 `openai-api/gpt-6.2-sol:high`，隔离树 `tmp/shared-run/{slice-binding,slice-oracle,parent-alias}/checkpoint.md` 为第 5 分钟检查点。恢复先核原运行与回执，再验批量对照、配置来源和别名反例。
- RV32IM 实见 61 个 kind、692 条记录。当前批次用 145 条取位记录核实原始参数，首批对照为 50 条切片与 2 条拼接。原始顺序数组仍缺证。[覆盖盘点](../tmp/shared-run/rv32-batch-ppuyPh/coverage/result.md)
- 目标是完整替换 `mode_run` 电路发射。优化与原序覆盖并进，跨 tick 独立取证。[技术设计](notes/2026-11-29-tc-execution-plan-design.md)
- Counter request 4 的原序与自动按需版各过 383 拍 simplexc/O2 对照，run 外字节不变。自动规划入口合入 `f0664fa`。[复跑](../tmp/shared-run/auto-review-u7gwpz/check.log)
- 32 位除法与取余的未插桩 O2 指令命中从 `1/1/1/1` 降至 `0/1/1/1`。添加无条件读者后回到原序。[复跑](../tmp/shared-run/u32-review-7NrJsr/) · [覆盖清单](../native/si/run_templates_coverage.md)
- 双档已共用归档入口。总线 16 组通过，冲突当拍完成提交。[复跑](../tmp/shared-run/u32-review-7NrJsr/)
- RV32IM 原样 O2 产物两次离线复跑前五拍一致。未播种主 RAM 时拒绝。[离线基线](../tmp/shared-run/rv32im-review-xmbVyM/)
- 旧片段重组、原模板改序与 S2a/S2 历史见 `eec523a` 和[旧接点复核](notes/2026-11-29-direct-generation-review.md)。
- **E1/E2 已结案。** 顺序深拷与关键链分离、早晚动作和共享累积作为输入与语义证据。E2 超时，只收经复核的静态证据。[E1](../tmp/gen-seam/e1-review-susuSR/check.log) · [E2](../tmp/gen-seam/e2-review-sB3oX6/check.log)
- **B1 离线已验收。** 已核旧收据及 B1.2 v3 的 21 项判据。正式 A/A 待接线冻结和单独实机授权。[旧收据复算](../tmp/post-g1/b1-review-2l4xn4/check.log) · [B1.2](../tmp/gen-seam/b12-final-CUut2p/check.log)
- **P1/H1 已结案。** P1 保留候选来源的部分证据。H1 为固定源手选根的离线记录，未派 H2。[P1](../tmp/post-g1/p1/evidence.md) · [H1](../tmp/post-g1/h1/evidence.md)
- **G1 结案未通过。** [复核](notes/2026-11-29-g1-s1-acceptance.md)保留错读者与私有槽缺口。

## 已验收资产（不重做）

- **S1** 已合入，[`simplexc/tick_plan`](../simplexc/tick_plan/README.md) 与[验收日志](../tmp/si-exec-wave1/s1-final-kXdScY/check.log)供离线固定夹具验证。
- **M0** 原厂基线 `feat/bench-sim@9cef18d`，[原始档](../tmp/bench-sim/)。不是 simplexc A/B。
- **M1** 同请求取证 build `25294874`：[RV32IM v6](../tmp/si-feedback/rv32im-v6-02/request/)、[Counter](../tmp/si-feedback/counter-v6-02b/request/)含完整端口；小反馈板 v4 缺正文。
- **M2** 已合入，`python tools/circuit_graph.py {report,inspect}` 供离线构图与查看。见[拓扑契约](specs/2026-11-28-circuit-graph-json.md)和[验收证据](../tmp/si-generation/m2-circuit-graph-evidence.md)。
- **旧 M3** `feat/si-demand-emission@7acc3af` 未验生产，不合并、不报提速；[原型证据](../tmp/si-generation/m3-demand-emission/evidence.md)。
