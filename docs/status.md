# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。

## 交付目标

2026-12-02 08:11:50–10:11:50 UTC 提高 Turing Complete 2.x 通用电路实机吞吐，保留默认语义。RV32IM-11-19 的阶段检查点是两项实测中位数均达 100 MHz，另验代表性非 CPU 板。私有实机同一时段只交给一名控制者，旧 `simctl` 继续兼容。后续校准保留 45 秒单轮与 +15…+45 秒取样窗，先取得四对有效 A/A，再用四对 AB/BA 验两项净收益。

## 技术模型与实现停点

- 长期路线是独立 `mode_run` 发射。复用游戏 `preorder` 准备的拓扑、布局与原生动作顺序，按 `PreparedRequest → SemanticGraph → ExecutionPlan → emit_run → 普通 SI → simplexc/O2` 工作。每次定义有版本，读者包括守卫、诊断及效果。验证早读晚写、refresh 缓存、回放和首停拍全部提交。生成候选完成整请求校验后再替换，失败回退原版。整板原 run 发射零调用及实际采纳仍待验，旧档缺 RV32IM／Counter 的 692／53 个原生下标。[发射顺序](notes/2026-12-01-emission-order/README.md)
- S1 共用模型已贯通。最大 RV32IM 混合回放含 545 条重发射、89 条空动作、58 条沿用原块，另一份四族独立投影替换 464 条。离线整请求回退与下一请求恢复通过。指标均限各自归档。[复跑](../simplexc/tools/splice_rv32im_families.md)
- 当前实机短线固定原游戏 SI，在 simplexc 的类型化中间表示依次执行 `exclusive_buses`、`fold_bit_broadcasts`、`division_demand`、`multiply_demand`。私有普通后端 `2961754` 逐请求读取 `[opt]`，四项默认关闭。16 种配置与 CLI 的机器码和入口一致，真实 RAM 离线 262144 拍及诊断 18 拍等价。[发布与复跑](notes/2026-12-02-four-hir-release.md)
- `735bab8` 保存具名 SDK。私有首开 Sandbox 已核同请求实际 JIT。无按键运行、暂停、复位通过。切板及切回可看到 Board 代际变化，两次未见新编译或 JIT，实机对照目前每轮独立首开。[控制工具](../tools/resident_board_control/README.md)

## 实机证据和当前交接（09:50 UTC）

- 正式通过的最新结果是单开按需除法，四对配对中位数 +3.71%，B 臂 48.735 Mtick/s。旧四总线＋位复制实验为 46.445→57.974 MHz（+24.82%），两因素尚无各自吞吐归因。当前四开已在私有 PID 62284 加载，入口 `0x58a0`，诊断 21 秒为 57.54 Mtick/s，实际 RAM 和复位通过。[除法验收](notes/2026-12-01-rv32im-division-live-ab.md) · [历史复算](../tmp/shared-run/high-concurrency/bus-factor/README.md) · [四开实机](../tmp/shared-run/high-concurrency/release-live/diagnostic-four-result.json)
- 四开正式收益未测定。CPU 19 的 12 次及 CPU 18 的 9 次原序均超过 2% 尾段波动上限，有效 A/A 均为零。换核把尾段波动中位数从 9.30% 降至 5.82%。`6c1dc695` 已于 09:39:35 UTC 清理实机，并复算采样与计数器。本批结束。[原批](../tmp/shared-run/high-concurrency/release-live/checkpoint.md) · [CPU 18 样本](../tmp/shared-run/high-concurrency/release-live-core/aa/result.json) · [释放凭证](../tmp/shared-run/high-concurrency/release-live-core/lease-released.json)
- rand-1 的实机 SI 四开与四关产物相同。`48935c7c` 在 PID 29496 核对两路 32 位信号与同请求 JIT，0–3 拍的延迟件提交和缓存按独立期望通过，显式刷新后线值通过。45 秒实机样本显示 10.059 kHz，实际 9,992 拍/s，速度设置为 10 kHz。全速待验。09:46:21 UTC 已交回私有实机。[双读数](../tmp/shared-run/high-concurrency/noncpu-live/phase-check/live-02-measure/result.json) · [归还](../tmp/shared-run/high-concurrency/noncpu-live/phase-check/lease-released.json)
- `0dc54f0a` 于 09:47:46 UTC 取得唯一实机锁，控制 PID 3652。运行 CPU 18 的独立固定窗重复性对照，保留旧尾段极差与趋势，按 30 秒窗双读数先验四对 A/A，再验 AB/BA。单轮旧尾段门结果继续按原协议判定。重复准备的 `1b04bfa7` 已撤回接手，CPU 5 边线保留预注册。截止 10:11:50 UTC，核对资料和退出状态。[当前批次](../tmp/shared-run/high-concurrency/release-live-window/README.md) · [实际控制锁收据](../tmp/shared-run/high-concurrency/release-live-window/lease-acquired.json)
