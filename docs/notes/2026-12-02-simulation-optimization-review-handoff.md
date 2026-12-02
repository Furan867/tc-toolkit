# Turing Complete 仿真系统独立审视交接

2026-12-02，代码基点 `bcf3400`。目标是提高通用电路的实际拍率并保持玩家可观察行为。RV32IM-11-19 的 100 MHz 是阶段检查点，另需非 CPU 对照。这里的架构、切入点、LLVM 选项和测量设施都可以重新选择。真正要保留的是电路状态、回放、刷新、设备效果、冲突诊断以及首次停机拍的完整提交。`tmp/`、`hotspot/workspace/` 下是本机保存的证据，Git 只分发源码和文档。跨机器审视从下文挑选所需产物另行移交。[现行设计](2026-11-29-tc-execution-plan-design.md) · [当前状态](../status.md)

## 1. 最新基线、候选和成本缺口

| 实验 | 吞吐与结论 | 判据及边界 |
|---|---|---|
| 12 月 2 日 `2961754`，simplexc/O2 四关→四开 | 显示 **42.145→56.152 MHz**，实际 **42.307→56.171 Mtick/s**。三对的配对增益中位数分别 **+32.626% / +32.915%** | RV32IM 真实 RAM、45 秒每轮、+15…+45 秒固定窗，CPU 18 仿真、CPU 10 渲染。4 对 A/A 给出 2.000% / 2.3855% 噪声带，A/B 三对全过带。20 次 A/B 启动中 13 次基线代码形状不符、1 次线程识别失败，缺一对，`passes=false`。该批将尾段极差和趋势记作诊断。按旧尾段门复算，六轮 A/B 都会拒收。 |
| 12 月 2 日四开采纳诊断 | **57.54 Mtick/s**，21.000061 秒推进 1,208,441,071 拍 | 独立私有 PID，真实 RAM、实载机器码、暂停和复位已核。单臂诊断。 |
| 12 月 1 日仅按需除法 | **+3.71% / +3.71%**，B 为 **48.759 MHz / 48.735 Mtick/s** | 4 对 A/A 和 4 对 AB/BA，旧尾段门及两项 2% 噪声带均通过，仿真线程固定 CPU 19。 |
| 旧四条互斥总线＋位复制 | **46.445→57.974 MHz，+24.82%**，按代码形状分层 +24.34% / +25.23% | 两臂各四轮，验明当次实际 JIT。历史源改写，两项的单独计时缺失。 |
| 旧宽选臂（图上按需下沉） | 两种地址形状约 **+10.82% / +15.01%** | 另一份历史对照，同时涉及乘除和操作数构造。 |
| rand-1 非 CPU 反馈 | 实际 **9,992 拍/s**，配置上限 10 kHz | 同请求产物与加载字节、提交和刷新线值已核。四项无命中且开关两臂字节相同，全速待测。 |

四开的 56.171 Mtick/s 折合 **17.80 ns/拍**，达到 100 MHz 需要再省约 **7.80 ns/拍（43.8%）**。这里的两臂中位数和配对增益中位数是两种统计量，各历史百分比绑定各自基线。原版生成＋simplexc 四关是最新 A 臂。原厂编译器、Steam 自由运行、私有受控 A/B 各有独立口径。[四开正式记录和复跑](2026-12-02-four-hir-release.md) · [原始配对](../../tmp/shared-run/high-concurrency/release-live-window/checkpoint.md) · [除法验收](2026-12-01-rv32im-division-live-ab.md) · [历史总线](../../tmp/shared-run/high-concurrency/bus-factor/README.md) · [宽选臂](../../tmp/shared-run/high-concurrency/wide-demand/result.md)

### 动态热点的证据限度

**最新四关和四开各自的指令热点分布仍缺。** 在检索的 41 份热点元数据与 60 份发布轮收据间按产物摘要匹配，命中为零。最新实机窗留有吞吐和调度数据。11 月 20 日和 22 日的原序 SI 规范化后与 12 月 2 日同源（`6350a8eb…`），可作历史定位线索。[当前采纳收据](../../tmp/shared-run/high-concurrency/release-live-window/ab/run-04/adoption.json)

| 日期与环境 | 可追溯的采样结果 | 缺口 |
|---|---|---|
| 11 月 22 日同源、带归档 RAM 的离线宿主，旧 simplexc 原序 `1c2d4d29…` | 3 秒，1,496 样本，1,273 个归属元件。字开关 22.8%、余数 13.8%、读端口 11.8%、MUX 10.7%、位开关 9.7%。`#426` 7.6%，读端口 `#3/#28` 4.5% / 2.7% | 旧产物、离线宿主 |
| 11 月 22 日同源宿主，旧自动组合 `0e85d068…` | 两个 3 秒窗，每窗约 1,500 样本、1,261 / 1,257 个归属元件。字开关 19.8% / 20.1%、读端口 12.5% / 14.8%、MUX 13.1% / 13.2%、位开关 12.2% / 12.3%。`#3/#28` 仍居前。每轮 2.5 亿拍，宿主约 61 Mtick/s | 旧宽选臂、总线及复制的组合，机器码与本次四开不同 |
| 11 月 29 日 `hook017` / `hook020` 实机快照 | 各 10 秒，9,999 / 10,000 个样本，归属分母 8,574 / 8,211。017 的字开关 22.2%、余数 15.8%、MUX 13.0%。020 的除法 21.6%、MUX 21.5%、字开关 17.1% | 两份都定位到实载产物。目标板同源、编译提交和活动 RAM 的身份证据不足 |
| 11 月 20 日私有 `rv32im-1119` 实机原序 | 两轮约 4,000 样本，几乎全在 `mode_run`。已归属元件中共享除法余数约 18.4–18.7%，`#426` 约 8.9–9.2%。只看总线诊断行则占全样本 4.5–5.2% | 当次实载字节匹配，**缺少实际 RAM 镜像** |

现有证据支持优先检查**选择／驱动网络和读端口路径**，其在最新四开上的绝对耗时和排名待测。采样占比随总工作改变，端口归因也可能包含地址生成、合流或前序依赖等待。`#426` 的成本包括整条总线结算。采样用于找路径，节省时间用未插桩产物另测。[带 RAM 原序报告](../../tmp/hwir-noncpu/alu-nested/profile-workspace/runs/2026-11-22_12-57-24_baseline_t3/report.md) · [旧自动组合](../../tmp/hwir-noncpu/auto-arm-hot/summary.txt) · [11 月 29 日 017 报告](../../hotspot/workspace/runs/2026-11-29_15-22-32_hook017_t10/report.md) · [020 报告](../../hotspot/workspace/runs/2026-11-29_15-23-47_hook020_t10/report.md) · [空镜像口径更正](2026-11-20-rv32im-live-hotspot-bus.md)

## 2. 已实现的优化及适用范围

四项都在 simplexc 类型化中间表示 HIR 中实施。CLI 和普通 DLL 按互斥总线、位复制、除法、乘法的顺序执行。产品默认四关，每请求读 `[opt]`。真实 Steam 安装有该能力，最近核查的本机配置处于四开。对同一归档 SI，已安装 DLL 的四关／四开编译产物与私有包对应实录摘要相等。16 种配置均做过游戏编译入口对 CLI 字节与入口对照，四开核过真实 RAM 262,144 拍与诊断 18 拍。[部署与回滚](2026-12-02-steam-deployment-handoff.md) · [发布 DLL 与回放](../../tmp/shared-run/high-concurrency/four-hir/handoff.md)

| 开关 | 原理和保守条件 | 独立证据与范围 |
|---|---|---|
| `--exclusive-buses` | 对共享线上全部驱动及读者查守卫和到达值版本。互斥成立后用条件写代替每驱动 OR/AND 累积和不可达冲突检查，保留全关、早读、缓存、刷新与可见效果。未知读写、守卫重赋值或重叠拒绝。 | 真归档自动发现五组，blob 24,348→23,580 B，refresh IR 相同，六个真实 RAM 检查点至 65,536 拍相同。旧四组单开 `.text` 减 752 B。独立实机吞吐缺失。代码 `simplexc/sema/exclusive_buses.cc`，早期证明 `native/si/bus_guard_proof.cc`。 |
| `--fold-bit-broadcasts` | 把同一 U1 的重复拼接还原为定宽整数掩码，常见形式 `0−x`，跟踪源和转换。任意字节复制等反例保留。 | 八份旧实机请求重编，和十条旧复制规则的 blob／入口／桩字节一致。98 份归档的离线筛查只有两份命中，其中一份的机器码改变。旧单开 `.text` 减 80 B。独立实机吞吐缺失。代码 `simplexc/sema/bit_broadcast.cc`。 |
| `--division-demand` | 识别同块、同稳定输入的 U32 商余，闭合读者需求。在无读者的路径跳过已有的共享机器除法。严格读者、未知调用及版本变动拒绝。 | 目标 `div` 在实际 RAM 262,144→0，诊断 18→11，无条件读者 18→18 且产物完全相同。四对实机 +3.71%。代码 `simplexc/sema/demand_guards.cc`。 |
| `--multiply-demand` | 识别同块 U64 乘积和纯整数读者，闭合版本和用途后下沉到唯一需求臂。拒绝逃逸、跨块值、直接内存操作数及严格读者。当前形态保住 O2 后的条件跳转。 | 目标 IMUL 在真实 RAM 前 24 拍 24→0，含 MUL 的诊断 24→4，严格读者 18→18 且产物相同。独立实机吞吐缺失。代码 `simplexc/sema/demand_guards.cc`。 |

[总线同源回放](../../tmp/shared-run/high-concurrency/bus-impl/result.md) · [位复制八请求](../../tmp/shared-run/high-concurrency-hir-zs5sQW/verified.json) · [乘法路径计数](../../tmp/shared-run/high-concurrency/hir-multiply/result.md) · [除法计数](2026-12-01-division-demand-pilot.md) · [组合观测](2026-12-02-four-hir-release.md)

旧机器码后处理仍可独立关闭。`tools/perf_opt/optimizer/core.py` 将常量送 `cl` 的变量移位换成立即数移位，`short` 可缩短重定位，`short_cse` 再去紧邻重复加载。原厂旧跑分约 +27.8%（等长版），`short` 缩短版的历史记录为 6.84→8.05 MHz。当前四开测试把 `rewrite` 设为 off。旧收益的基线和现代 simplexc/O2 相差很大，适合挖机器落码的思路。[机器码机制](../facts/perf-tooling.md#机器码改写) · [历史统计](2026-10-18-freq-refactor-batch2.md)

## 3. 哪些思路收益小或失败

- **纯除法消失仍只提高 3.71%。** 真实程序不需要目标除法的观察成立。旧空 RAM 热点近 19%，有镜像的旧宿主也曾归属余数 13.8%，它们和新实机实验的执行环境、产物和分母不同。只删一个站点仍留下符号修正、操作数组装和选臂，以及整拍其余成本。旧同源三臂后来归因到较宽的乘法区域，其中目标 `imul` 为 `24/24/4`，局部附带操作数构造为 `24/24/8`。短宿主的除法墙钟复跑曾给出 −1.65% 和 +1.53% 两种符号，轮询和调度足以掩盖信号。[除法离线计时](2026-12-01-division-demand-pilot.md#配对耗时) · [宽区域计数](../../tmp/shared-run/high-concurrency/wide-demand/result.md)
- **通用纯区域重编曾只得到 +0.56%。** 已校验实际 RAM 的 19 区＋3 冲突证明方案测得 46.737→46.997 MHz，差异在当时波动内。八路反馈 `ir-dense` 的 8 个区域重写后 blob 完全相同，原 O2 已完成这些化简。旧大范围重发射覆盖率也没有可归因的实机吞吐证据。[带 RAM 试验](2026-11-20-hardware-ir-loaded-ab.md) · [区域原型](2026-11-20-hardware-ir-regions.md)
- **源级省工容易被 O2 或分支执行成本抵消。** U8 按需加法被变回每拍一个 `inc`，两版同为 15 条执行指令。首版 HIR 乘法也被变回无条件 `imul`。U32 样本四组里虽省一次除法，其他路径总指令数仍上升。同一需求直方图的顺序重放与打乱重放，商的离线差分别 −0.785 和 +0.767 ns/拍。分支预测是可检验解释，现有记录没有硬件误预测计数。[计划站点](2026-12-01-demand-plan-search.md) · [顺序实验](../../tmp/shared-run/lead-family-review/cost.md) · [乘法修订过程](../../tmp/shared-run/high-concurrency/hir-multiply/result.md)
- **跨拍状态驻留的最小尝试受阻。** Counter 中公开槽的读写各 `383→28`，但携带值挤到栈上，对该值的动态访存总数 `766→3142`。逻辑逐拍和首停拍通过，原生分配调用交接处已有物理槽原版 2、候选 1 的反例。该观察点是否有真实外部读者仍缺证。单槽方案无法直接推广。[驻留报告与站点](../../tmp/shared-run/parallel-opt-review-aQ2549/cross-tick/evidence.md)
- **跨拍纯计算缓存的成本和命中都受限。** 原始 RAM 的 262,144 拍里，相邻操作数只重复 268 对（0.1022%），目标除法零需求。独立诊断 ROM 的 11 次需求命中 6 次，局部指令 `110→217`，缓存臂仍执行 5 次除法。需求守卫、键和结果必须在同一版本上闭合，未需求拍只更新键会写错寄存器。复用的绝对延迟和收益在本实验未验明。[纯计算复用](../../../.wt/tc-toolkit/pi-worktree-819ff34e-0b55-428e-bb62-5106f4964017-s0-0/tmp/shared-run/pure-reuse/evidence.md)
- **试图归因单项的时候基线先失败。** 旧总线/复制四臂已重建和验状态，离线 `timing.py` 先在 A 的尾段趋势或扩幅失败，单项时长未验收。实机搁置轮次还曾因 UI 控制、地址导致的原序机器码形状不一致及线程识别而被拒。两批 CPU 19／18 末十点扩幅中位数 9.30%／5.82%，调度变化与真实拍率波动共同出现。相关数据不足以单独区分抢占、频率变化、其他并行负载。固定同一个原始板名或提高 PID 重试数无法补齐这些差异。[四臂实验](../../tmp/shared-run/high-concurrency/bus-factor/README.md) · [换核与计数](../../tmp/shared-run/high-concurrency/release-live-core/checkpoint.md)

## 4. 系统分层与性能归因

`存档 → 游戏 preorder 展开/连网/分配状态 → 游戏发射 SI → compile.dll → simplexc HIR → LLVM O2 → COFF 装配/JIT → 仿真线程`

| 层 | 已有能力 | 缺口及优先证据 |
|---|---|---|
| 游戏生成与独立 SI 发射 | 保存同请求拓扑、端口、驱动、run/refresh 源码。独立模板覆盖切片/拼装、常量、逻辑、算术译码、共享总线、状态、RAM、部分外设。Counter 53 动作、383 拍贯通；最大同板混合回放 545 重发射＋89 空动作＋58 原块。可重建范围较小的 464 条候选过长窗。 | 实际生产仍用游戏发射。历史两板缺 692/53 个原生动作下标，`TCORDER1` 读写已离线验。须核当前请求真实顺序、外围契约、首停拍、事务回退、下一请求和原 run 调用归零。发射本身花的是编译前时间。对每拍成本的影响来自它生成的默认求值域、OR/AND 结算、缓存和控制流。入口 `services/si_archive.py`、`tools/circuit_graph.py`、`native/si/run_templates.cc`、`native/si/run_transaction.cc`。 |
| 语义图 | `PreparedRequest` 绑定请求、动作、端口和状态槽。`SemanticGraph` 为定义、状态和 RAM 保留值版本，记录选择臂、效果、原生位置及边界读者。驱动之间可以有合法早读，先读的值与末尾总线不同。 | 旧 SI 文本布局不足以替代同拍真实版本、所有读者或设备效果证据。未知边界应保守。原序和优化共用普通 SI 发射。入口 `native/si/run_plan.hh`、`run_plan.cc`。 |
| 执行计划优化 | 原序块、条件分支、值汇合可验证。局部一读者及相邻双读者共享守卫、同守卫专门化、有限提名搜索。搜索只有候选上界唯一最低并严格胜过原序下界才替换，成本表可由外部传入。 | 全图需求传播、互相影响的多个守卫、联合搜索、代表性动态成本及生产连线待完成。整板 HIR 四项收益独立于该离线规划器。入口 `native/si/demand_plan.cc`、`native/si/run_plan.cc`。 |
| simplexc 和机器码 | SI 解析、类型/语义分析，构建 HIR，经 LLVM `default<O2>` 和原生代码生成，装配带入口和外部桩的游戏 blob。当前四项是局部类型化改写。 | O2 可能投机求值、改变条件跳转、重复派生或产生寄存器溢出。保存 COFF 和未插桩实际执行路径定位成本。布局、缓存缺失、分支误预测与取指/解码的相对贡献仍待测。入口 `simplexc/frontend/`、`simplexc/sema/hir.hh`、`simplexc/codegen/llvm_ffi.cc`、`simplexc/cli/simplexc_cli.cc`、`simplexc/shell/simplexc_core.cc`、`native/backend/simplexc.c`。 |
| 状态与运行机制 | `mode_run` 内按拍求值和提交，外层按 burst（一次连续处理一批拍）处理命令、限速、发布与 UI。刷新另有路径，可能读拍首旧值或驱动回放。rand-1 已现场区分拍号发布、逻辑状态提交和活动线刷新。 | RAM 读端口热点可能包含真实 load、地址链、掩码与选择，当前缺分类账。寄存器状态驻留要跨调用闭合观察边界，单槽实验已有反证。burst/刷新/操作系统调度可能影响墙钟，最新两臂暂无各自纯运行机制日程分解。 |

[完整设计和行为约束](2026-11-29-tc-execution-plan-design.md) · [生成机制与边界](2026-12-01-si-generation/TC-SI.md) · [顺序缺口](2026-12-01-emission-order/README.md) · [事务接入缺口](2026-12-01-run-request-transaction.md) · [模板验收](../../native/si/run_templates_coverage.md) · [rand-1 相位](../../tmp/shared-run/high-concurrency/noncpu-live/phase-check/README.md)

## 5. 待验证的优化假设

以下方向是独立审视的实验选项，按能排除的原因排列。

1. **量出最新四开余下 17.80 ns/拍的构成。** 对同一活 RAM、同一原序机器码形状，取四关、四开的未插桩热点和线程时间账。分别量仿真线程硬件周期/拍、CPU 秒/墙秒、周期/CPU 秒。再按计算、驱动、状态、运行外围归并。若两臂差别主要来自执行机会，先解决测量环境。若同一负载出现指令前端或 load 延迟，再按测到的路径决定主攻点。
2. **做同源单项与交互归因。** 重用已有总线／复制四臂，给 `2961754` 加上逐项启用／从全开移除的对照。先通过固定 O2 计数和路径采样择候，再做实机时长。以 ns/拍 算边际与交互量。关注额外命中的网 1227、原有四组和顺序敏感的早读。四项叠加结果不足以预测任何一项被移除后的效果。
3. **把选臂优化扩大到共享控制区域。** 评估同一译码或条件驱动的多路分派、跨块需求并集、移除重复符号还原和整字运算。有高收益的旧宽选臂证据与严格读者反例，可作复用夹具。用实际程序的守卫序列检查分支成本，不同需求频率的长程行为也要覆盖。比较直接 HIR 重写、完整语义图发射、LLVM pass 或控制流重构，按同源同语义的动态省工取舍。
4. **量化 RAM/状态和跨拍机制。** 当前仍可探索状态分组和寿命缩短、加载合并、减少地址重算、按热点切短函数以降寄存器压力。先将图上的读端口归因落到 load、分支、地址链与栈访问，再选择实现。跨拍、多拍联合或变更执行机制可用现有首停/刷新/回放测试设计证明；完整版本域与跨边界状态交付是前置技术问题。传统 FPGA 级事件队列、位并行或复用 CIRCT/XLS 是待比较方向，当前没有在 TC 通用语义和真实负载上的收益证据。[备选 IR 讨论](2026-11-21-hardware-ir-decision-direction.md)
5. **找会命中的非 CPU 板。** rand-1 是长周期回归例。另选有变动负载、可持续运行、包含可证互斥驱动或有条件昂贵链的真实板。离线 `133.si` 的八路移位互斥试点可作为构造和负例来源，已验 2,048 拍但会结束。[移位试验](../../tmp/hwir-noncpu/shift-133/summary.txt) · [rand-1 资产与独立期望](../../tmp/shared-run/high-concurrency/noncpu/README.md)

## 6. 复用工具进入实验

| 目的 | 入口与第一项可复查输出 |
|---|---|
| 构建同配置的 A/B | `python simplexc/tools/build.py simplexc_cli objs`。CLI `--src <SI> --stdlib simplexc/corpus/stdlib_prefix.si --objs-dir simplexc/build/objs --out <blob> --ir-out <IR> --obj-out <COFF> --verbose`。给 B 单加一个选项，保存两臂 flags、SI、CLI／LLVM／对象 SHA、`.entry` 和 `.stubs`。生成端对照固定 simplexc/O2；编译端对照固定 SI。源码 help 在 `simplexc/cli/simplexc_cli.cc`。 |
| 回放板、核状态和效果 | `simplexc/tools/check_rv32im_archive.py` 的 `--asset-root tmp/si-feedback/rv32im-v6-02 --archive <asset>/request --candidate <SI> --work <新目录>` 先跑五拍，`--commit-window archive`／`diagnostic` 做长窗和独立期望。同 SI 多 flags 复用 `tmp/shared-run/check_rv32im_flag_pair.py` 或构建好的四项包。Counter 入口见 `simplexc/README.md` 与 `native/si/README.md`。`simplexc/tools/difftrace/README.md` 的 `--tick-mark` 有拍界时才可按拍差分；无拍界只收终态。 |
| 快速验证候选机器路径 | 对两臂固定 O2 的 `.obj` 用 `objdump -d -M intel`。复用 `native/si/check_u32_divmod.sh` 和 `simplexc/tools/check_multiply_demand.py` 的 GDB 站点计数，核 COFF、blob 和映射字节一致。采一份真路径与严格读者负例。IRQ/分支/缓存计数依宿主另取，断点计数与速度采样分开。 |
| 取实际热点与连线 | `hotspot/run.py --artifact <bin> --sidecar <json> --pid <本次 PID> --no-sim-control -w 10`，同请求 JIT 和 sidecar 摘要匹配，另验活动 RAM。`hotspot/consumer/README.md` 有 `suspend`／ETW 及中断开销口径。`tools/circuit_graph.py`、`services/si_archive.py`、`tools/check_si_emission_order.py` 将保存的请求连到元件与原生动作。 |
| 复算最新成绩及复制实机环境 | `python -X utf8 -B tmp/shared-run/high-concurrency/audit_fixed_window.py` 只读复算。`tmp/shared-run/high-concurrency/release-live-window/README.md` 和 `checkpoint.md` 是已装配 SDK runner 的入口，复跑用新目录和新时间窗，保留历史收据。冻结 A/A 和 AB/BA、同源/形状、活动 RAM、初态、实际机器码、两读数。旧 `tools/bench_sim.py` 主要用于原厂对照和收据校验，simplexc 四开测量使用此处的专用 runner。实机实验在获得相应控制授权后进行。 |
| 撤销或解释 Steam 展示 | `docs/notes/2026-12-02-steam-deployment-handoff.md` 记录正式路径、根 `opt.ini`、当前摘要与恢复原件。用户自由开自己的板。下一版用户入口用 Python，窗口和测试台须作为独立验收项。 |

完整设施索引 `TOOLS.md`。现有契约/装配/运行边界查 `docs/facts.md`。历史执行停点和验收规范查 `docs/status.md` 与 `docs/superpowers/plans/2026-11-29-tc-execution-plan-milestones.md`。如果路线改变，先固定要保留的行为和量化判据，然后对原版生成、simplexc 和新路线做同次对照。
