<!-- 整体重写，禁止追加。≤80 行。 -->
# 状态

目标：在不变更仿真语义的前提下，提高通用电路的真实仿真吞吐。RV32IM 是大型基准之一，不是优化特判。

- **当前 M2 已交付，等顶层验收。** 分支 `feat/circuit-graph`（基线 `9cef18d`，不推送、不合并）。
  `python tools/circuit_graph.py {report,inspect}` 从已验身份的 M1 归档构版本化 `graph.json`（v1），
  并从同一份数据生成可双击的离线 HTML。RV32IM 档（692 元件 / 619 网 / 9592 边）与小反馈板档
  （无端口正文，端口关系全显「未知」）都过了正例；错版本、悬空边、换源、缺端口块四类反例走正式
  CLI 全部非零且不写报告。契约 `docs/specs/2026-11-28-circuit-graph-json.md`，证据
  `tmp/si-generation/m2-circuit-graph-evidence.md`，报告 `tmp/si-generation/m2-reports/`。
- **M1 已验收（build `25294874`）。** 小板 `tmp/si-feedback/v4-01/request-fixed/`：实收逐字相同，
  运行读状态槽 260，刷新从旧值缓存 261 重放。RV32IM `tmp/si-feedback/rv32im-v6-02/request/`：同请求
  元件链、层级、端口及运行/刷新发射可复算；网 2154 的五驱动与读者有现场端口证据，互斥性未证。
  `python tmp/si-generation/topology_negative.py` 验原档通过、缺／重／错端口拒绝。`v6-01` 保留为失败轮。
  证据 `tmp/si-generation/m1-rv32im-hierarchy-rework.md`。
- **M0 已验收：** `feat/bench-sim@9cef18d`，`tools/bench_sim.py {plan,run,compare}`。两次同板同程序的
  RV32IM 原厂中位数 6.923 / 6.943 MHz（30 点，差 +0.29% 是自然波动），拍增量交叉值 6.915 / 6.950 MHz。
  不要与 `simplexc` 优化成绩横比。
- **M0 证据：** `tmp/bench-sim/feedback-wrong-board-05/`（PID 15644）编译/JIT 入口与机器码一致；实收源码
  归一化后等于反馈板、不等于 RV32IM，`simctl.run` 未调用，无采样。`feedback-live-03`（PID 37392）正例
  通过。实机仅私有副本，窗口模式、简体中文，不改正式安装/档案。
- **复跑。** `python -m unittest tools.test_circuit_graph_data tools.test_circuit_graph_cli
  tools.test_circuit_graph_html`（41 项）；`python -m unittest tools.test_bench_sim tools.test_bench_compare
  tools.test_bench_evidence tools.test_bench_wait tools.test_bench_diagnosis`（51 项）；`python
  tools/check_deps.py`。生成报告见证据 §1。原厂结果复算：`python tools/bench_sim.py compare
  tmp/bench-sim/rv32im-live-01/result.json tmp/bench-sim/rv32im-live-02/result.json`。用 `compile_seq` /
  `jit_seq` 选收据，不取退出时的最后一份。见 [bench_sim 设计](specs/2026-11-26-bench-sim.md)。
- **下一步 M3（未开始）：** 首个受控的按需发射切片，靶子 `simplexc/corpus/src/082.si` 的 `Set` 覆盖计数器
  写回；需要该场景的 M1 归档与 M2 图。见 [分阶段设计](specs/2026-11-27-si-generation.md)。
- **历史结果别混用：** 早期未验工作负载的读数无效；带镜像短窗[不能分辨 +0.56% 与波动](notes/2026-11-20-hardware-ir-loaded-ab.md)。更晚私有长窗及未接正式安装的停点见 `feat/tc-demand-regions@d812dd6:docs/status.md`。
