<!-- 整体重写，禁止追加。UTF-8 字符数不超过 3000。 -->
# 状态

恢复先读[战略](strategy.md)、[技术设计](notes/2026-11-29-tc-execution-plan-design.md)、[里程碑](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)和[共用接口](superpowers/plans/2026-12-01-shared-run-interface.md)。本次两小时交付窗为 15:17–17:17 UTC。

## 交付停点

本地 `main` 已接入 `96ea587`：切片、缓冲、常量、比较与 MUX、打包与拆分、加乘与译码、探针与父件收尾、开关、状态对、RAM、键盘和停机效果共用版本化值图。多端口入口同时保留原始配置针和实际发布值。两批收尾交付和回执齐备。[集成验收](../tmp/shared-run/release-final-integration/handoff.md)

双族组合 221/221、纯族 148/148、算术与译码 10/10、配置 16/16。独立打包 51/52，余下的 #45 与键盘 #43 同图执行过。四组强制停机在逻辑拍 2 停机并完成该拍的缓存、后置状态写和回调。Counter 原序及按需两臂各通过 383 拍，整请求回退、编译失败和下一请求恢复均有离线回归。覆盖按同请求记录去重。[族与效果回归](../tmp/shared-run/release-final-integration/)

## 从源码重建与整板回放

干净树重建 `simplexc_cli`、运行时对象和 native 驱动后发现四份冻结夹具缺后增的两段空配置。修复位于 `simplexc/tools/splice_rv32im_families.py`，在校验冻结夹具身份和摘要后为驱动补两段零计数，仍逐族核发射摘要和真实 `--origins`。顶层已在 `96ea587` 的算术、外设与 RAM 组合代码上重新构建驱动并重新生成四族整板候选。

候选 SI SHA-256 `e9e86c515d1fe049e0f58a49fed7c752d87c0cb592c9cc41ea945f2f43f8dcdb`。共替换 464/692 条，核对 14 条重叠和网 2189 的七个读者。启动五拍、真实 RAM 262144 拍、诊断 ROM 18 拍均通过。两个长窗的提交点、PC/取指/下一 PC、32 个寄存器和七个映射区一致。#210 故障候选在第 0 拍检出下一 PC 0 与预期 `0x80000004` 的差异。[命令](../simplexc/tools/splice_rv32im_families.md) · [最终复跑](../tmp/shared-run/final-delivery/repro-URQ0a8/)

早先扩大到 RAM/状态/总线的整板组合实测替换 545/692 条，余下 147 条沿用原版。此前两组长窗相同，属单独的按记录投影证据。[扩大组合](../tmp/shared-run/lead-family-review/ram-prefix-recheck/464/)

## 实机与后续工作

正式吞吐测量已有用户授权。私有副本的最新正式基线为 0/4 有效 A/A 配对。五轮因尾部波幅失效，另一轮 stop 和六轮 run 因前台校验失效。实机控制任务已结束，最后检查时私有游戏和控制锁均已退出。首批旧工作树清理过，部分逐秒原始样本缺失，后续测量改用持久目录。[基线结果](../tmp/shared-run/formal-bench-persist/aa-default/aa-result.json) · [持久证据](../tmp/shared-run/formal-bench-persist/)

`simplexc_cli --division-demand` 默认关闭。固定 O2 的实际目标除法在上述原始 RAM 窗口由 262144 次降到 0，诊断 ROM 18 次降到 11，有无条件读者时维持 18 次且产物逐字节一致。[干净构建和机器计数](../tmp/shared-run/release-clean/result.md)

优先缺口是完整同请求原生下标正文、剩余整板发射行为及正式采纳。固定构建 `25294874` 的 RV32IM、Counter 旧档分别缺 692/53 个下标，离线使用显式 `observed_region`。原生绑定已核 656/692 个动作的本地端口角色。后续需以真实原生下标复核顺序、原 run 调用归零、事务回退后的下一请求，再按已冻结身份、相同稳态窗和噪声带评估实际净收益与 100 MHz 检查点。[原生证据](../tmp/shared-run/release-native/handoff.md) · [正式验收](superpowers/plans/2026-11-29-tc-execution-plan-milestones.md)
