<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

顶层恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。

## 当前停点：逻辑模板与共享需求规划通过离线验收

- 当前阶段完整替换 `mode_run` 电路发射，按模板与公共机制分批，完整覆盖独立验收。优化沿用已知热点和既定算法，在相关语义等价后并行验证按需计算、条件专门化和执行计划搜索。跨 tick 独立取证。[TC-SI 研究](notes/2026-12-01-si-generation/TC-SI.md) · [归档复跑](../tmp/si-emitter-review-P6BFtx/check.log)
- Counter request 4 已通过[共用接口贯通](superpowers/plans/2026-12-01-shared-run-interface.md)。独立原序与按需两臂走同一图和发射入口，固定 simplexc/O2 对照各过 383 拍，覆盖输出、回放、缓存及提交，错请求、缺读者和错版本均拒绝。两臂在 Set 路径的实际指令数相同。[逐拍复跑和反汇编](../tmp/shared-run/bridge-review-MBcyV9/)。已合入 `main@bc1819e`。首批并行任务已复跑，模板入口覆盖目标构建 105 个 kind 中的 12 种已验形态，自动按需规划器通过 18 项判据与 32 个离线拍样本。顶层临时接线在 Counter 上自动选中同一计划，两臂各过 383 拍。[验收日志](../tmp/shared-run/parallel-review-xMijpE/)。两项已合入 `main@83a67a5`。Counter 离线入口已接入自动规划，独立复跑的两臂区域和无探针 O2 产物与此前验收一致。[复跑](../tmp/shared-run/auto-review-u7gwpz/check.log)，已合入 `main@f0664fa`。
- 一位逻辑门模板 `9bb4e13` 已独立复跑真值表、拒绝测试及 Counter 两臂各 383 拍，发射区域与无探针 O2 产物逐字节不变。纳入主线后已核 17 个 kind 的特定形态。[复跑日志](../tmp/shared-run/gate-review-DOcfHI/)。
- 双读者需求合并 `f809dd0` 已收正式回执并与模板在同一树复跑。四种选择臂组合通过，新增读者或缺边界证据时保留原序。Counter 两臂各过 383 拍，非探针产物与原验收逐字节相同。共享 U8 增量在未插桩 O2 产物中仍每拍求值。[合并前复跑](../tmp/shared-run/restart-review-xTRuwr/)。合入 `main@d8e9ce3`。
- 32 位无符号除法与取余的下一批离线验证已派发。运行 `a1685da1-caa8-44e4-9656-a9eae3c8f09b`，基线 `d8e9ce3`，`openai-api/gpt-6.2-sol:high`。第 6 分钟检查点为隔离工作树 `tmp/shared-run/u32-div/checkpoint.md`，18 分钟硬截止。用 RV32IM 归档核对模板语义，再用固定夹具数未插桩 O2 产物的实际除法次数。
- 旧片段重组、原模板改序与 S2a/S2 历史见 `eec523a` 和[旧接点复核](notes/2026-11-29-direct-generation-review.md)。
- **E1/E2 已结案。** 顺序深拷与关键链分离、早晚动作和共享累积作为输入与语义证据。E2 超时，只收经复核的静态证据。[E1](../tmp/gen-seam/e1-review-susuSR/check.log) · [E2](../tmp/gen-seam/e2-review-sB3oX6/check.log)
- **B1 离线已验收。** 已核旧收据及 B1.2 v3 的 21 项判据。正式 A/A 待接线冻结和单独实机授权。[旧收据复算](../tmp/post-g1/b1-review-2l4xn4/check.log) · [B1.2](../tmp/gen-seam/b12-final-CUut2p/check.log)
- **P1/H1 已结案。** P1 保留候选来源的部分证据。H1 为固定源手选根的离线记录，未派 H2。[P1](../tmp/post-g1/p1/evidence.md) · [H1](../tmp/post-g1/h1/evidence.md)
- **G1 结案未通过。** [复核](notes/2026-11-29-g1-s1-acceptance.md)保留错读者与私有槽缺口。原版 SI 生成报告旧单超时（todo `#3/#4`）。
- 当前主线为 `main`。

## 已验收资产（不重做）

- **S1** 已合入，[`simplexc/tick_plan`](../simplexc/tick_plan/README.md) 与[验收日志](../tmp/si-exec-wave1/s1-final-kXdScY/check.log)供离线固定夹具验证。
- **M0** 原厂基线 `feat/bench-sim@9cef18d`，[原始档](../tmp/bench-sim/)。不是 simplexc A/B。
- **M1** 同请求取证 build `25294874`：[RV32IM v6](../tmp/si-feedback/rv32im-v6-02/request/)、[Counter](../tmp/si-feedback/counter-v6-02b/request/)含完整端口；小反馈板 v4 缺正文。
- **M2** 已合入，`python tools/circuit_graph.py {report,inspect}` 供离线构图与查看。见[拓扑契约](specs/2026-11-28-circuit-graph-json.md)和[验收证据](../tmp/si-generation/m2-circuit-graph-evidence.md)。
- **旧 M3** `feat/si-demand-emission@7acc3af` 未验生产，不合并、不报提速；[原型证据](../tmp/si-generation/m3-demand-emission/evidence.md)。
