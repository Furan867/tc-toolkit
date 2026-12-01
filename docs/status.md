<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

恢复顺序为[项目战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)。执行边界见[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)。恢复判别由顶层先盲答再自验。无法自行解决的疑问或决策冲突才上提。

## 当前停点

- 本阶段完整替换 `mode_run` 电路发射。独立发射与单拍规划并行，跨拍取证独立推进。HIR 从热点提名，固定 SI 及 O2 验证机器码省工。[设计](notes/2026-11-29-tc-execution-plan-design.md)
- 工作流 `e5461d6e-afed-48b0-994e-3d0113cae254` 基于 `5ee09dc`，原截止 2026-12-01 15:12:04.595 UTC，模型及推理档均已核 `openai-api/gpt-6.2-sol:high`。第 5 分钟检查点在各树 `tmp/shared-run/` 下的同名任务目录。待办 `#98`。
  - `e84e62cd-82b3-4b80-8d65-4ee35615ecea` 带配置静态切片 `slice101-template`。
  - `f4b406e1-e6bf-4345-8dae-d57cb0b6dc4d` U32 比较与移位 `word-compare`。
  - `d3659590-4930-4174-aabb-cfaaa78478e0` 类型化热点广播规约 `hir-broadcast`。
  - `7efa39fb-9af6-42c6-9391-71752b6c5635` 固定 O2 成本校准 `search-cost`。
  - `819ff34e-0b55-428e-bb62-5106f4964017` 跨拍纯计算复用取证 `pure-reuse`。
- 上一批五项交付已验收，Counter 合并后两臂各过 383 拍，发射段与旧版一致。[复跑](../tmp/shared-run/parallel-opt-review-aQ2549/)
  - `b987ba7` 同守卫共享需求专门化。两种极性均逐拍等价，按需和专门化各为 `14/14/14/14` 条指令，`.text` 逐字节相同。显式入口供独立验收。
  - `f6a981c` 有界计划搜索，验证 18 项。比较原序与合法候选的成本区间。商余夹具各省一次 `div`，四拍总指令数分别增加 15、22，真实耗时待校准。[复跑命令](notes/2026-12-01-demand-plan-search.md)
  - `bdadc4e` 四种 U32 位运算模板，8 条真实记录、10 组输入共 80 项输出和整页状态一致。[覆盖](../native/si/run_templates_coverage.md)
- HIR 热点取证在保持 SI 输入和编译配置的数值夹具中替换 #681/#671 的两个初始化式，必经符号位广播序列 `18→3` 条，3 条 `imul` 消失。原样/候选固定 RAM 的启动五拍一致。通用类型化匹配器及默认吞吐待验。[复跑](../tmp/shared-run/parallel-opt-review-aQ2549/hir-hotspot/)
- Counter 跨拍驻留实验首停拍仍提交 42。第二拍原生分配调用前的物理槽为原版 2、候选 1。无探针 O2 的直接携带值访存从 766 增至 3142 条。当前驻留方案停在交接证据和栈访问成本。[复跑](../tmp/shared-run/parallel-opt-review-aQ2549/cross-tick/)
- `117` 普通形态已合入 `e65afe7`，13 条记录、39 组对照过验。`101` 的 132 条配置已从固定存档独立恢复，带符号切片模板待接。三网总线的父端收尾计数已复跑，完整顺序仍缺事件 14 的 692 个下标正文。[复跑](../tmp/shared-run/slice-followup-szoQq9/)
- 多组延迟和 RV32IM 启动五拍检查已合入 `24a13b6`，缺主 RAM 在首条 run 前拒绝。[工具](../simplexc/tools/check_rv32im_archive.md)

## 既有证据与执行边界

- M1 同请求取证 build `25294874`，含 [RV32IM v6](../tmp/si-feedback/rv32im-v6-02/request/) 与 [Counter](../tmp/si-feedback/counter-v6-02b/request/) 完整端口。共用归档入口 `services/si_archive.py`。M2 [拓扑契约](specs/2026-11-28-circuit-graph-json.md)，入口 `python tools/circuit_graph.py {report,inspect}`。
- M0 原厂基线 `feat/bench-sim@9cef18d`，S1 [离线计划夹具](../simplexc/tick_plan/README.md)。旧 M3 `feat/si-demand-emission@7acc3af` 保持隔离。E1/E2、P1/H1、G1 入口见 `git show f3be69c:docs/status.md`。
- B1 离线判据已验，正式 A/A 待接线冻结并获实机授权。实机加载、整请求回退和默认吞吐按里程碑独立验收。[B1.2 验证](../tmp/gen-seam/b12-final-CUut2p/check.log)
