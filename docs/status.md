<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

顶层恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。

## 当前停点：独立 SI 发射路线与共用模型已确认

- 当前阶段完整替换 `mode_run` 电路发射，按模板与公共机制分批，完整覆盖独立验收。优化沿用已知热点和既定算法，在相关语义等价后并行验证按需计算、条件专门化和执行计划搜索。跨 tick 独立取证。[TC-SI 研究](notes/2026-12-01-si-generation/TC-SI.md) · [归档复跑](../tmp/si-emitter-review-P6BFtx/check.log)
- 下一步是[共用模型贯通](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md#1-交付与验收)。复用 M2 拓扑和 S1 反例，明确[共用接口](notes/2026-11-29-tc-execution-plan-design.md#共用模型与接口)并用真实归档验证。当前无实施任务在跑。
- 旧片段重组、原模板改序与 S2a/S2 历史见 `eec523a` 和[旧接点复核](notes/2026-11-29-direct-generation-review.md)。
- **E1/E2 已结案。** 顺序深拷与关键链分离、早晚动作和共享累积作为输入与语义证据。E2 超时，只收经复核的静态证据。[E1](../tmp/gen-seam/e1-review-susuSR/check.log) · [E2](../tmp/gen-seam/e2-review-sB3oX6/check.log)
- **B1 离线已验收。** 已核旧收据及 B1.2 v3 的 21 项判据。正式 A/A 待接线冻结和单独实机授权。[旧收据复算](../tmp/post-g1/b1-review-2l4xn4/check.log) · [B1.2](../tmp/gen-seam/b12-final-CUut2p/check.log)
- **P1/H1 已结案。** P1 保留候选来源的部分证据。H1 为固定源手选根的离线记录，未派 H2。[P1](../tmp/post-g1/p1/evidence.md) · [H1](../tmp/post-g1/h1/evidence.md)
- **G1 结案未通过。** [复核](notes/2026-11-29-g1-s1-acceptance.md)保留错读者与私有槽缺口。原版 SI 生成报告旧单超时（todo `#3/#4`）。
- 主工作树为 `feat/bench-sim`。

## 已验收资产（不重做）

- **S1** `feat/si-plan-s1@9740087`，[隔离工作树](../tmp/worktrees/si-plan-s1/)、[验收日志](../tmp/si-exec-wave1/s1-final-kXdScY/check.log)。仅证离线固定夹具，未合并。
- **M0** 原厂基线 `feat/bench-sim@9cef18d`，[原始档](../tmp/bench-sim/)。不是 simplexc A/B。
- **M1** 同请求取证 build `25294874`：[RV32IM v6](../tmp/si-feedback/rv32im-v6-02/request/)、[Counter](../tmp/si-feedback/counter-v6-02b/request/)含完整端口；小反馈板 v4 缺正文。
- **M2** 已合入，`python tools/circuit_graph.py {report,inspect}` 供离线构图与查看。见[拓扑契约](specs/2026-11-28-circuit-graph-json.md)和[验收证据](../tmp/si-generation/m2-circuit-graph-evidence.md)。
- **旧 M3** `feat/si-demand-emission@7acc3af` 未验生产，不合并、不报提速；[原型证据](../tmp/si-generation/m3-demand-emission/evidence.md)。
