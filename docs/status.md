<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

顶层恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。

恢复判别由顶层先盲答、再对独立判据自验。无法自行解决的疑问或决策冲突才上提。

## 当前停点：实现静态切片与核对收尾

- 多组延迟和 RV32IM 五拍验收已合入 `main@24a13b6`。Counter 各过 383 拍，RV32IM 缺 RAM 在首条 run 前拒绝。[复跑](../tmp/shared-run/rv32-batch-ppuyPh/)
- 工作流 `0e397b92-2330-4c3c-aa3f-62624c69efc6` 基于 `00bd7de`，原截止 2026-12-01 14:30:53.247 UTC。`907bde35-1d32-42e8-8bbd-679bca4b3f7c` 实现 117，`5d3435c8-4457-4814-811b-ee9de1deed31` 核对 101 离线配置，`4bfc44af-63ca-4b76-9654-b11f0398b2df` 核对父端收尾计数。均为 `openai-api/gpt-6.2-sol:high`，第 5 分钟在各树 `tmp/shared-run/{slice117,slice101-offline,bus-tail-binding}/checkpoint.md` 落检查点。待办 `#96`。
- 批量证据已顶层复跑。`117` 的 13 条同请求取参匹配，`101` 的 132 条缺配置正文。52 条参考样本过 1,820 项对照，改位号失败 3 项。父端 38 个值别名和 4 个收尾动作已分开核对。原始顺序数组仍缺证。[复跑](../tmp/shared-run/slice-review-4z1GfZ/) · [覆盖](../native/si/run_templates_coverage.md)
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
