# TC 仿真优化设施

做仿真优化前先查这份清单：按要回答的问题选现有入口，不重做采集、差分和跑分工具。当前在追什么见 [状态](docs/status.md)，目录分工见 [地图](docs/map.md)，技术判据和限制见 [事实](docs/facts.md) 与 [踩坑记录](docs/pitfalls.md)。命令从仓库根执行；表内另注分支的工具不在当前工作树。

## 优化链路与比较基线

`preorder → generate_source → .si → compile.dll → JIT 机器码`。可在展开/连网、SI 发射或编译器处改写；不是只能改一层。`simplexc` 已能替代原编译器：`.si → 类型化 HIR → LLVM IR → default<O2> → 游戏 JIT 产物`，见 [实现](simplexc/codegen/llvm_ffi.cc#L105)。研究发射优化时以**原版 `.si` + 同配置 simplexc/O2**对照；研究 HIR 优化时固定 `.si`。不要把原厂编译器的跑分当作这条对照。

单拍变换沿用逐 tick 状态等价；跨拍按游戏可观察行为等价另行验证，具体观察边界见[技术方案](docs/notes/2026-11-29-tc-execution-plan-design.md#2-正确性契约)。RV32IM-11-19 的默认档 100 MHz 是阶段检查点，不是上限或规则适用范围；当前优先真实仿真吞吐，不把编译时间、内存和代码体积当成首要约束。

## 按问题找入口

| 要回答的问题 | 设施、入口与产物 | 使用边界 |
|---|---|---|
| 游戏这次编译究竟收到了什么、产出了什么？ | [转发层](native/compile/compile_hook.c)捕获 `.si`、`.bin`、`manifest.tsv`、`hook.log` 到 `tmp/hook/`；[部署 CLI](tools/perf_opt/cli.py) 有 `status`、`build-deploy`、`restore`。 | 日志与摘要用来辨认实跑实现和实际产物，不只看 `opt.ini`；捕获目录是工作区，不能当长期语料。详见[转发契约](docs/facts/forwarding.md)。 |
| 如何离线编出两种产物、看 O2 有没有消掉某项工作？ | [simplexc](simplexc/README.md) 的 `simplexc_cli`、[构建入口](simplexc/tools/build.py)、[CLI 说明](simplexc/cli/README.md)；[离线调用原厂 DLL](tools/try_compile_dll.py)；[产物与装配口径](docs/facts/build-assemble.md)。 | CLI 和游戏壳各有编译胶水；新增 pass 或配置后，实际字节未核对前不能把 CLI blob 当成游戏里的 blob。见[管线分叉记录](docs/bugs/2026-11-07-simplexc-cli-shell-pipeline-duplication.md)。 |
| 当前构建有哪些可观测或可接管的游戏函数？ | [原生 hook 设施](native/README.md) 提供 `tc_loader.exe`、`tc_agent.dll` 和产品接口；[agent CLI](tools/agent_cli.py) 可查点、调用、读/导出捕获；[点签名](tools/signatures.py)、[画像工具](tools/agent_profile.py)、[符号与 PE 工具](tools/decompile/README.md)用于找点与版本核对。 | 先核对构建、签名及活进程身份；地址不跨进程沿用。设施提供接入机制，不等于已有通用的 `preorder` 或 `generate_source` 替代实现。 |
| 展开图里的元件、端口、驱动、读者对应哪些 `.si` 行？ | 已有[生成前取证](docs/notes/2026-11-20-pre-simplex-graph-spike.md)、[RV32IM 同请求拓扑证据](tmp/si-generation/m1-rv32im-topology-evidence.md)、[Counter 同请求档](tmp/si-feedback/counter-v6-02b/request/)和[离线交互图](tmp/si-generation/rv32im-explorer.html)。`python tools/circuit_graph.py {inspect,report}` 可把已验归档转成图并查询；见[复跑与契约入口](tmp/si-generation/m2-circuit-graph-evidence.md#1-复跑命令与实测)。 | 运行和刷新分开看；看到多个驱动不等于证明它们互斥。旧档缺正文时不能冒充完整归档。 |
| 实际时间花在哪些元件、源行和函数？ | [热点归因](hotspot/README.md)：`python hotspot/run.py` 用源码到机器码坐标表（sidecar）把采样地址映射回元件、源行和函数，产出 `report.md` / `report.html`；也可用 `--artifact <bin> --sidecar <json>` 直接指定匹配的产物和坐标表。[采样器](hotspot/consumer/README.md)支持 Suspend、ETW。 | 归因前核对实跑 JIT 产物与定位用 blob 同一，且 RAM 真在执行目标程序；[缺 RAM 的旧采样](docs/notes/2026-11-20-rv32im-live-hotspot-bus.md)不能借作该工作负载分布。采样占比用来选题，不等于可兑现的提速。 |
| 优化后每拍状态是否与原来一致？ | [语料和离线宿主](docs/facts/corpus-host.md)：`simplexc/corpus/`、[RV32IM-11-19 快照](simplexc/corpus/rv32im/README.md)、`simplexc/tools/host/host.py`；[difftrace](simplexc/tools/difftrace/README.md)可记录访存、差分及回查指令。`python simplexc/tools/check.py --list` 查现有判据。 | `difftrace diff --state` 不带已验证的 `--tick-mark` 只比终态；检查点等价也不是全拍等价。只比较状态不能证明无副作用的计算真的被跳过，另看机器码路径或执行计数。 |
| 同一份真实 CPU 负载的两份现成机器码谁更快？ | [离线 CPU 整板回放](simplexc/tools/bench_cpu_replay.md)：`python simplexc/tools/bench_cpu_replay.py`。现成 blob 配同源 SI 和 RAM，先与原厂核语义检查点，再按固定拍数交替计时。 | 不启动游戏，不代表实际 JIT 采纳与游戏内速度。 |
| 实机有没有提速、有没有跑错板或跑空 RAM？ | [SDK 私有实机测试](tools/resident_board_control/README.md)：`python tools/resident_board_control/benchmark.py {capture,run,audit}`。支持原厂与 simplexc、单轮与配对 A/B，核对 SI、实际 JIT、负载和复位，离线复算原始样本。 | 适用于固定版 Sandbox；不操作 Steam 或玩家原档。旧 [bench_sim](docs/specs/2026-11-26-bench-sim.md) 保留用于既有原厂收据，不作为新的 A/B 入口。 |
| 如何控制仿真或单独观察主频？ | [仿真控制](services/simctl.py)可重编译、运行/暂停；[一次读频](tools/read_freq.py)与[被动采样](tools/watch_freq.py)提供基础读数，参见[主频口径](docs/facts/perf-tooling.md)。 | F6 是切换而非幂等的「启动」；改配置后需等重编译，不能沿用上次编译的样本。单独读频不替代整套身份与负载验证。 |

## 能复用的实验，不是现行产品能力

- **生成端按需发射**：`feat/si-demand-emission@7acc3af` 有 Counter 的离线判定、改写与逐行发射原型；缺同请求的游戏生成实机验收，不是提速成果。见[证据与复核](tmp/si-generation/m3-demand-emission/evidence.md)。
- **区域按需、总线和位复制**：`feat/tc-demand-regions@d812dd6` 的[分支停点与 A/B 记录](tmp/worktrees/tc-demand/docs/status.md)保存了私有实机的产物核验、长窗 A/B 和未接入的部分。原始记录在 `tmp/hwir-noncpu/measured-runner/logs/`。这是现成试验设施和单板证据，不是当前生成端已交付，也不是未公开的外部 HIR 实现；本机没有工作树时用 `git show d812dd6:docs/status.md` 查记录。
- **机器码后处理**：[既有改写器](tools/perf_opt/optimizer/core.py)、[余量扫描](tools/perf_opt/optimizer/analyze.py)、[等价检查](tools/check_shift_equiv.py)仍在；默认关。旧编译器上的收益不代表 simplexc/O2 后仍有对应余量。

`tmp/` 下的链接指本机既有证据，不是随 git 分发的测试资产。需要重跑实机或替换 DLL 时，先查[当前授权与停点](docs/status.md)；实机实验使用私有副本，不操作正式游戏或玩家原档。
