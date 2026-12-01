<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。恢复判别由顶层先盲答再自验。无法自行解决的疑问或决策冲突才上提。

## 当前停点

- 完整替换 `mode_run` 电路发射。独立发射、单拍规划和跨拍取证并行。HIR 从实测热点提名，在固定 SI 下独立核对 O2 后的实际工作。[设计](notes/2026-11-29-tc-execution-plan-design.md)
- 工作流 `89cd3d1d-6c00-4217-a26d-b91379b459c6` 基于 `f3be69c`，原截止 2026-12-01 14:50:58.111 UTC。全部已核 `openai-api/gpt-6.2-sol:high`。各隔离树工作目录见下，第 5 分钟 `checkpoint.md`。待办 `#96`。
  - `882c5b33-ada0-40bd-8d43-b29d5e9f6424` 条件专门化，`tmp/shared-run/specialize/`。
  - `77edbc98-964a-4b58-9795-088abb8b6e18` 有界执行计划搜索，`tmp/shared-run/plan-search/`。
  - `42672a84-0bcb-4844-8986-3adf25a48215` 跨拍热状态驻留取证，`tmp/shared-run/cross-tick/`。
  - `501e9f08-f12c-4edf-8102-9a53703c4e72` HIR 热点取证，`tmp/shared-run/hir-hotspot/`。
  - `b2e5c5ea-78c4-4f83-954d-ed5028a44633` U32 位运算模板，`tmp/shared-run/word-logic/`。17 条记录的下一批参考已过 170 项，比较与移位变异均检出。[参考](../tmp/shared-run/u32-logic-reference/reference.log)
- 前一工作流 `0e397b92-2330-4c3c-aa3f-62624c69efc6` 到期。保留提交 `dbcff10` 已独立验收，普通 `117` 的 13 条记录、52 个端口及 39 组 O2 输入对照通过。Counter 两臂各过 383 拍，发射区域与旧版字节一致。复跑 `bash native/si/check_slice117.sh simplexc/build/simplexc_cli.exe <输出目录>`。[复核](../tmp/shared-run/slice-followup-szoQq9/117/) · [覆盖](../native/si/run_templates_coverage.md)
- `101` 的 132 条切片配置已从固定 RV32IM 存档独立恢复，交换两记录的设置双双失败。下一批可接带符号静态切片模板。三网总线收尾已用原始端口字段和 SI 可见顺序复跑，父件可消费计数而不写值。完整独立顺序仍缺事件 14 的 692 个下标正文。[复跑](../tmp/shared-run/slice-followup-szoQq9/)
- 多组延迟和 RV32IM 启动五拍检查已合入 `24a13b6`。原样候选通过，缺主 RAM 在首条 run 前拒绝。[复跑](../tmp/shared-run/rv32-batch-ppuyPh/) · [工具](../simplexc/tools/check_rv32im_archive.md)
- 自动按需原序/优化 Counter 各过 383 拍。未插桩 O2 夹具中 DIV/MOD 命中 `1/1/1/1→0/1/1/1`，加入无条件读者则走原序。[Counter](../tmp/shared-run/auto-review-u7gwpz/check.log) · [除法](../tmp/shared-run/u32-review-7NrJsr/)

## 既有证据与执行边界

- M1 同请求取证 build `25294874`，含 [RV32IM v6](../tmp/si-feedback/rv32im-v6-02/request/) 与 [Counter](../tmp/si-feedback/counter-v6-02b/request/) 完整端口。共用归档入口 `services/si_archive.py`。M2 [拓扑契约](specs/2026-11-28-circuit-graph-json.md)，入口 `python tools/circuit_graph.py {report,inspect}`。
- M0 原厂基线 `feat/bench-sim@9cef18d`，S1 [离线计划夹具](../simplexc/tick_plan/README.md)。旧 M3 `feat/si-demand-emission@7acc3af` 保持隔离。E1/E2、P1/H1、G1 入口见 `git show f3be69c:docs/status.md`。
- B1 离线判据已验，正式 A/A 待接线冻结并获实机授权。实机加载、整请求回退和默认吞吐按里程碑独立验收。[B1.2 验证](../tmp/gen-seam/b12-final-CUut2p/check.log)
