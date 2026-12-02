# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。改游戏、配置或回滚前读 [Steam 安装交接](notes/2026-12-02-steam-deployment-handoff.md)。

## 目标与交付停点

提高 Turing Complete 2.x 通用电路的实际仿真吞吐，保留默认语义。RV32IM-11-19 的阶段点为两项测量中位数均达到 100 MHz，另验非 CPU 代表板。2026-12-02 北京时间 16:11:50–18:11:50 的时间盒已结束。窗口内冻结可复跑产物和私有实机结果，Steam 安装在窗后完成。当前没有活动子任务或私有实机租约。启动下一轮前明确达到什么算交付、检查点和测量停点，并给 Steam 部署核验及用户交接保留时间。

## 普通游戏的状态

- Steam 构建 `25294874` 的正式安装已换 `compile.dll`，保留原厂 `compile_real.dll`。由 `18070f5` 的普通 `hook` 目标构建，实际安装对同一 RV32IM 归档 SI 通过原厂、四关、四开离线核验，四关和四开各自匹配已归档产物。最近检查是 2026-12-02 19:14 北京时间，`opt.ini` 选 `ours_with_fallback`，四项已开启。重新接手要查实时配置和 PID。备份、安装摘要和日志位置见 [Steam 安装交接](notes/2026-12-02-steam-deployment-handoff.md)。
- 游戏生成 SI，simplexc 在编译时按 `[opt]` 使用 `exclusive_buses`、`fold_bit_broadcasts`、`division_demand`、`multiply_demand`。四项对应 CLI 参数。用户要在自己的 Steam 游戏自由验证。后续操作入口用 Python，供 pwsh 调用。说明先交待部署层、配置和回退。用户要求简短负责人汇报，文件名后给可复制的纯文本路径。

## 已核性能与尚缺的证据

- `2961754` 的私有包 16 种开关组合与 CLI 的产物一致，四开通过实际 RAM 262144 拍及诊断 18 拍离线对照。私有 PID 62284 已加载同请求四开机器码，诊断为 57.54 Mtick/s。旧两批 21 次基线均超尾段波动上限。独立固定窗新批建立四对 A/A，测得三对 AB/BA 的配对增益中位数 +32.63% 主频、+32.91% 实际拍率，实际拍率 A、B 中位数 42.307、56.171 Mtick/s。20 次启动耗尽，四对验收还缺一对，100 MHz 未到。[四项优化交付](notes/2026-12-02-four-hir-release.md) · [本批终态](../tmp/shared-run/high-concurrency/release-live-window/checkpoint.md)
- 此前单开按需除法有四对正式验收，+3.71%，B 臂 48.735 Mtick/s。旧四总线＋位复制实验 +24.82%，单项吞吐未归因，和当前组合的收益各自按对应版本与测量条件引用。[除法验收](notes/2026-12-01-rv32im-division-live-ab.md) · [旧组合](../tmp/shared-run/high-concurrency/bus-factor/README.md)
- rand-1 已核实机同请求 JIT、0–3 拍的逻辑提交及刷新后线值。四开和四关产物相同，45 秒内实测约 9,992 拍/s，设置上限 10 kHz。全速测量入口已构建并验证暂存，下一步是实机读回时钟并验证全速。[复跑与证据](../tmp/shared-run/high-concurrency/noncpu-live/phase-check/README.md)
- `735bab8` 的私有具名 SDK 支持首次开板的同请求 JIT 核验、无按键运行、暂停和复位。SDK 切板产生新代际，切换两次均未观察到新编译；私有测量用独立首开。每负载固定 45 秒、+15…+45 秒取窗，先四对 A/A 再四对 AB/BA。一个私有实机控制者，旧 `simctl` 继续兼容。[控制工具](../tools/resident_board_control/README.md)

## 独立 SI 发射

`PreparedRequest → SemanticGraph → ExecutionPlan → emit_run → 普通 SI → simplexc/O2` 已离线贯通。最大 RV32IM 混合回放为 545 条重发射、89 条空动作、58 条原块。原序及失败后整请求回退、下一请求恢复有离线判据。当前可执行入口面向归档。游戏接入、整板原 run 发射零调用及实际采纳待验，旧档缺 RV32IM／Counter 的 692／53 个原生下标。保留缓存、回放和首停拍提交。[离线入口](../simplexc/tools/splice_rv32im_families.md) · [顺序取证](notes/2026-12-01-emission-order/README.md)
