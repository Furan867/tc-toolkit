# G1/S1 顶层复核停点

> 历史验收记录。

两项已通过 intercom 正式交付；门禁通过不等于里程碑通过。[原任务契约与时间盒](../superpowers/plans/2026-11-29-g1-s1-dispatch.md)不变。

- **G1 已退回，DS 确认，原时间盒已过，不自动重开。** [交付](../../tmp/si-exec-wave1/g1/evidence.md)的身份与原样解析可留作部分证据。`run_g1.py negatives` 原有负例通过；在 Counter 的 `run_g1.load('counter')` 结果内，将网 380 的端口宽度全部改成 1 再调用 `_require_widths`，实测接受。原定义是 U8，1 来自选择器的 U1。`bind_probe.py:234` 用相邻注释定边界，`:743` 只核 AST 行号与字面宽度，未证类型和结构范围。经 intercom 已退回 `tc-ds-lead-4`，未授权返工。架构仍要求实际类型化结构；若档案不足，最小来源记录是待裁决的替代，不能直接假定接点已证。
- **S1 停机判据未通过顶层复核，已正式退回 DS。** [`24257c1` 交付](../../tmp/si-exec-wave1/s1/delivery.md)的 `primary,mutant,halt` [复跑产物](../../tmp/si-exec-wave1/s1-review-FpcOZP/)表明主例和单护卫反例通过。只在新输出目录的生成源码把 `if cycle == 3` 改为 `if cycle == 999` 再编译，[反例](../../tmp/si-exec-wave1/s1-halt-counterexample-JkFOWp/halt/shared_div.si)仍让 `--only halt` 全绿。复现：导入 `simplexc/tools/check_tick_plan.py`，在 `compile_arm` 的包装里改该一行再调用原函数，`main(['--only','halt','--work',新目录])`。验收壳 :236 每拍另发 `sim.tick(n)`，:425–444 不核停止拍。真正判据须在一个目标超过 halt 点的 run 内，独立核对首次停机、同拍提交、后续拍未发生，并击穿此反例。复核未改 S1 跟踪文件。

- **S1 `98902be` 复验：首停拍已证，同拍状态写未证。** [完整复跑](../../tmp/si-exec-wave1/s1-reaccept-Gh9WHL/check.log) 7 组全绿；单次 run 目标 8，停在 `cycle=3`，计数 5、`diag=3`；不可达停机计数 9。另将生成稿的两个输出 `store` 一并包进 `if cycle != 3`，保留诊断、停机和计数，[同拍漏写反例](../../tmp/si-exec-wave1/s1-state-mutant-rznxBK/check.log)仍让原 `--only halt` 全绿。固定 p/q 使上一拍也是 `[13,13]`，终值不能证明停机拍写入。已退回该项：使单次 run 的停机拍写与上拍可区分，或独立记录该拍实际写入，并击穿此反例。

- **S1 `9740087` 最终通过。** 在干净提交上运行构建入口、`python simplexc/tools/check_tick_plan.py`（指定新的 `--work`）及 `python tools/check_deps.py`，均退出 0。[复跑日志](../../tmp/si-exec-wave1/s1-final-kXdScY/check.log) 8 组通过；抽查实际两条状态写指令 `0x331` / `0x338`（同目录 `halt/shared_div.asm` 与 `halt/single.gdb`）。目标 8，首次停于第 3 拍，两槽实际写各 5 次；漏写反例各 4 次，不可达停机执行 9 次。已通过 intercom 通知 `tc-ds-lead-5`；仅验收原单离线夹具，不代表生产绑定、吞吐或合并批准。

- **G1 追加窗口第一次交付未通过。** [DS 交付](../../tmp/si-exec-wave1/g1/followup/evidence.md)与[独立复跑](../../tmp/si-exec-wave1/g1-followup-review-I20SEf/check.log)确认 HIR 能读出 Counter `vid380:U8`，直接读者是 `store(+382)`，其他读者在持久槽下游。`typed_bind.py:235` 仍扫后代 Cast，声明 64 位被选择器内部的 S64 转换错误接受。删唯一 reader 后 `counter_witness` 拒绝，`:662` 原样返回仍报 `bound_branch_passed=True`。`:179` 只数声明，`:278` 只收 VarDecl 子树定位行；未证到达定义版本及可替换块的来源和效果边界。已退回，由 `tc-ds-lead-4` 在原追加窗口内交完整证明或最小缺口，不增加预算。

- **G1 追加窗口第二次交付：旧反例通过，整体仍不通过。** [复跑日志](../../tmp/si-exec-wave1/g1-followup2-review-wLuoN8/check.log)确认 64 位和缺直接读者已正确拒绝。新门对同字节错请求 `4→5` 报绑定成功；在原稿副本唯一读者前插入 `vid380 = U8 0` 后经 sema 仍报初始定义 `1/1`。`typed_bind.py:730` 未消费同请求拓扑，端口宽度为按板常数；结构路径/整行字节仅保留为定位证据。已通知 DS 停止继续给探针打补丁，只结案：区分现有证据未接起来与档案实际缺失，列最小缺口，不再实现。

- **G1 追加窗口已结案，里程碑未过。** [DS 结案](../../tmp/si-exec-wave1/g1/followup/evidence.md)区分了门未接身份/赋值证据与档案缺槽角色。独立用 `run_g1.load('counter')` 的 `blocks` 网集合与原稿 `#SIMULATION_STATE + N` 偏移集合对照：36 条端口网、129 个原稿偏移；`260/380` 在端口网中，`382/383` 不在。仅证端口记录没给这些偏移的归属和角色，不证所有 93 个非端口偏移都是持久状态，也不证任何单拍候选都需要新增字段。顶层推荐先用现档寻找不跨未知效果的单拍区域；原读写保留并当作边界。仅当必要候选确实跨越该缺口，再裁决最小来源取证；未审批不派。

- **G1 更换见证后仍未通过，触发重评接入。** [交付](../../tmp/si-exec-wave1/g1/replacement/evidence.md)和 [`run.sh` 复跑](../../tmp/si-exec-wave1/g1-replacement-review-NhXhIq/delivery.log)均为绿。在绑定的身份核验之后替换待解析的源码（原档不改）：RV32IM 网 1901 在元件 532 的用途改读 `vid1881`，在 525 定义后补一个读 `vid1901` 的局部初始化，使两边仍各有两个读者。经真实 sema 后，[反例](../../tmp/si-exec-wave1/g1-replacement-review-NhXhIq/reader-counterexample.log)仍把 HIR 的 525/531 使用当成端口 531/532 绑定，原样返回仍绿。`replacement/probe.py:305` 只比数量，`:476` 的候选定位又建立在注释和命名惯例上，没有独立的端口到实际使用对应。这是避开私有槽后仍出现的结构问题；两个见证的端口、类型与语句定位可保留，但不能作为改写授权。已通知收工，不更换第三个见证；私有槽限制独立保留。

G1 未过不启动 S2。B1 未派，无实机授权。
