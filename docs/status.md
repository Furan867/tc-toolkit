<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

顶层恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。

## 当前停点：推进 RV32IM 独立发射

- 从 `main@58e0d37` 接续待办 `#93`，推进多组延迟元件的状态绑定、RV32IM 离线验收入口和归档覆盖。
- 当前阶段完整替换 `mode_run` 电路发射，按模板与公共机制分批，完整覆盖独立验收。优化沿用已知热点和既定算法，在相关语义等价后并行验证按需计算、条件专门化和执行计划搜索。跨 tick 独立取证。[TC-SI 研究](notes/2026-12-01-si-generation/TC-SI.md) · [归档复跑](../tmp/si-emitter-review-P6BFtx/check.log)
- Counter request 4 已用[共用框架](superpowers/plans/2026-12-01-shared-run-interface.md)离线生成原序与自动按需两版，各过 383 拍 simplexc/O2 对照。外围和 refresh 保持原字节。人工图规划器的 18 项判据、32 拍样本已验收。自动规划入口合入 `f0664fa`。[复跑](../tmp/shared-run/auto-review-u7gwpz/check.log)
- 五种一位逻辑门已验真值表、拒绝用例与 Counter 回归。[复跑](../tmp/shared-run/gate-review-DOcfHI/)
- 双读者需求合并已合入 `d8e9ce3`，共享 U8 增量在未插桩 O2 产物中仍每拍求值。[复跑](../tmp/shared-run/restart-review-xTRuwr/)
- 32 位除法和取余 `8b23f1f` 通过顶层复跑。对同一双读者夹具，商、余数的未插桩 O2 指令命中均从 `1/1/1/1` 变为 `0/1/1/1`，加无条件读者回到原序。Counter 两臂各过 383 拍。[复跑](../tmp/shared-run/u32-review-7NrJsr/)。已核原清单外的 RV32IM kind，[覆盖口径](../native/si/run_templates_coverage.md)为当前已知 114 个中 19 个有已验形态。
- 归档导出 `8f0b26e` 与双驱动测试 `35dd742` 已复跑。Counter、RV32IM 的 run 范围与 M2 端口已可从同一离线入口读取。两个原始顺序数组均缺证。总线 16 组通过，实测异值冲突时仍提交当前拍，下一拍未执行。[复跑](../tmp/shared-run/u32-review-7NrJsr/)
- U32 取负与选择模板、Counter 共用归档入口通过合并前复跑。原序算术夹具与历史编译结果一致，158 个 Python 测试及 Counter 两臂各 383 拍通过。[合并前复跑](../tmp/shared-run/word-review-asZRXb/)
- RV32IM request 2 原样 simplexc/O2 产物在两次独立离线宿主启动中前五拍一致，PC 跳转、返回地址和栈指针符合指令推导。未播种主 RAM 的样本在第一条 run 命令前拒绝。可复用的脚本与记录见[离线基线](../tmp/shared-run/rv32im-review-xmbVyM/)。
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
