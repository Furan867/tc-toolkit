<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口契约](superpowers/plans/2026-12-01-shared-run-interface.md)。有恢复判别题时顶层先盲答再自验，有疑问或决策冲突才上提。[协同规约 §8](../.pi/prompts/dev-mode-v2.1.md#8-状态与恢复)

## 压缩停点与并行任务

待办 `#98` 的工作流 `e5461d6e-afed-48b0-994e-3d0113cae254` 基于 `5ee09dc`。五项正式交付及整批回执已到，待顶层验收。原截止 15:12:04.595 UTC。已启动的五项均核为 `openai-api/gpt-6.2-sol:high`。后续新会话、顶层新派单按[项目模型授权](../AGENTS.md)使用 `xhigh`，本机运行配置在 `.pi/settings.json`。

每行给出子运行 ID 和证据目录名。隔离树在 `../.wt/tc-toolkit/pi-worktree-<ID>-s0-0/`，树内检查点在 `tmp/shared-run/<目录名>/checkpoint.md`。独立探针已用两条局部规则重建 RV32IM 的 221 条观察正文。[路线复查与试点建议](notes/2026-12-01-emitter-route-audit.md)

| 子运行 / 证据目录 | 交付与验收重点 |
|---|---|
| `e84e62cd-82b3-4b80-8d65-4ee35615ecea` / `slice101-template` | 已交付 `42b959a`，用存档配置生成首批 50 条 U32→U1/U8 切片。验 50×35 项、交换配置的反例与 Counter 回归。 |
| `f4b406e1-e6bf-4345-8dae-d57cb0b6dc4d` / `word-compare` | U32 比较和移位已交付 `710aa18`，待顶层验收。复核 17 条记录的 170 项结果、#399→#400 依赖、有符号比较和 ASR 的 U5 位移量。 |
| `d3659590-4930-4174-aabb-cfaaa78478e0` / `hir-broadcast` | 离线 CLI 的默认关闭广播规约已有子树提交 `9bfc66f`。检查点报固定 SI 自动命中 10 处。验 #681/#671 的 18→3 指令、RAM 五拍和混源、重赋值、遮蔽反例。 |
| `7efa39fb-9af6-42c6-9391-71752b6c5635` / `search-cost` | 离线测量已交付 `result.md`，使用六份固定 O2 产物。核对原序/按需换序测量、相同直方图下的顺序影响、U8 对照及噪声。 |
| `819ff34e-0b55-428e-bb62-5106f4964017` / `pure-reuse` | 组内报告原始 RAM 的 262,144 拍均无除法需求，独立 ROM 中缓存 6/11 命中。先核原始轨迹、需求条件与未插桩机器路径。 |

恢复先核原工作流的最新回执、各树 HEAD 和原截止。按实收范围复跑正反例，保留超时任务的提交与工作树。两路发射可能同时修改运算定义、模板分派及读者收集，在隔离树组合后回归 Counter 两臂、原有切片、计划搜索及专门化。顶层验收通过后合入本地 `main`，依已核证据续派下一批，保持发射和优化并行。

## 已验收基线和边界

- 目标为完整替换 `mode_run` 电路发射，优化与原序共用语义图。已验 25/114 类各至少一种形态（约 22% 的种类覆盖）。整阶段按整板逐拍等价、真实采纳、整请求回退和默认吞吐分别验收。[覆盖清单](../native/si/run_templates_coverage.md) · [里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)
- 上批条件专门化 `b987ba7`、有界搜索 `f6a981c`、四种 U32 位运算 `bdadc4e` 已合入。Counter 两臂各过 383 拍。专门化夹具两版 O2 均每拍 14 条指令。商余按需夹具四拍各少一次 `div`，总指令数分别增加 15、22。[上批复跑](../tmp/shared-run/parallel-opt-review-aQ2549/) · [搜索判据](notes/2026-12-01-demand-plan-search.md)
- HIR 热点夹具已验证符号位广播必经序列 18→3、固定 RAM 启动五拍一致。跨拍单槽驻留已搁置，因原生调用前槽值 2/1 可区分、携带值访存从 766 增至 3142。[HIR](../tmp/shared-run/parallel-opt-review-aQ2549/hir-hotspot/) · [跨拍](../tmp/shared-run/parallel-opt-review-aQ2549/cross-tick/)
- `117` 的 13 条配置切片已验。`101` 的 132 条配置已从固定存档恢复。父端收尾的三网计数已复核，独立确定整板发射顺序仍缺事件 14 的 692 个下标正文。RV32IM 有原样五拍离线基线。[归档复核](../tmp/shared-run/slice-followup-szoQq9/) · [五拍工具](../simplexc/tools/check_rv32im_archive.md)
- M1 两档的构建为 `25294874`，使用 `services/si_archive.py` 和 M2 拓扑入口 `tools/circuit_graph.py`。旧 M3 `feat/si-demand-emission@7acc3af` 保持隔离。实机启动、附加、采集、DLL 替换与正式 B1/S3 测量另取授权。[RV32IM](../tmp/si-feedback/rv32im-v6-02/request/) · [Counter](../tmp/si-feedback/counter-v6-02b/request/) · [B1.2](../tmp/gen-seam/b12-final-CUut2p/check.log)
