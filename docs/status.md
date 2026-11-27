<!-- 整体重写，禁止追加。≤80 行。 -->
# 状态

目标：在不变更仿真语义的前提下，提高通用电路的真实仿真吞吐。RV32IM 是大型基准之一，不是优化特判。

- **当前：`feat/bench-sim` 已过 M0（原厂实机基线验收），等顶层复核。** `tools/bench_sim.py {plan,run,compare}` 接线完成并已提交。两次 RV32IM 同板同程序，30 点中位数 **6.923 / 6.943 MHz**（+0.29%，是两轮自然波动，不是优化收益），拍增量交叉读数 6.915 / 6.950 MHz。原厂编译器与优化过的 `simplexc` 数字不能横比。
- **进板失败现在能分诊。** 探针每秒刷 `evidence/stage.json`（`button_calls`／`sandbox_calls`／`first_menu_ms`／`attempted_ms`／`enter_failures`／`entered`／`compile_seq`／`jit_seq`），失败档把阶段名写进 `diagnosis.json`：`no_signal`／`no_frame`／`no_menu`／`menu_pending`／`menu_idle`／`menu_hit`／`enter_failed`／`entered_no_compile`／`compiled_no_jit`／`identity_mismatch`。入板后停止刷新，采样窗口内不再有本进程的文件 I/O。
- **真实错板已命中。** `tmp/bench-sim/feedback-wrong-board-04/`：实际加载反馈板但要求 RV32IM 身份，同一私有 PID 的 `compile-000001` 与 `jit-000001` 字节与入口配对上，原始 `.si` 经 `canonical_source` 复核等于反馈板、不等于 RV32IM，拒绝原因落在 `.si` 身份不符，`simctl.run` 未被调用（未发 F6），`result.json` 为 `blocked` 且无 `samples`。旧的两轮空白档（`-01`、`rv32im-bad-live-image-01`）没有 `stage.json`，不能用来判断当时停在哪一步。
- **两处已修的实测缺陷。** `publish` 原先用 `CREATE_NEW` + 不覆盖的 `MoveFileExW`，同名终态只能写一次——`stage.json` 因此只留下入板前那一份、`entered` 永远读成 0；现已改成按线程号命名临时文件并 `MOVEFILE_REPLACE_EXISTING`。`_wait_capture` 原先一见身份不符就等到 60 s 才报，把错板说成「还没有进入 Sandbox」；现在保留**第一份**不匹配证据并给 8 s 宽限（`_GRACE_AFTER_MISMATCH`），「先编空板、后编目标板」的会话不会被误拒。
- **运行行为。** `rv32im-live-02/window-check.json` 测得私有窗口 815×571、屏幕 2560×1440；退出后私有 `settings.txt` 保留窗口模式和 `Chinese (Simplified)`。未改正式游戏和玩家存档，测试进程均已关闭。
- **复跑。** `cmake --build native/build --target tc_loader tc_bench_probe tc_bench_payload_test`；`native/build/tc_bench_payload_test.exe`；`python -m unittest tools.test_bench_sim tools.test_bench_compare tools.test_bench_evidence tools.test_bench_wait`；`python tools/check_deps.py`；`python tools/bench_sim.py run --case tmp/bench-sim-cases/rv32im.json --label <新名> --samples 30`（反馈板换 `feedback.json`）；`python tools/bench_sim.py compare tmp/bench-sim/rv32im-live-01/result.json tmp/bench-sim/rv32im-live-02/result.json`。错板复跑：`python tmp/bench-sim-cases/run_wrong_board_m0.py`（改 `LABEL`）。结果中的 `compile_seq` / `jit_seq` 是采样窗口用到的记录，退出可能另编空板，离线回放不要取目录最后一份。设计与边界见 [设计](specs/2026-11-26-bench-sim.md)、[计划](superpowers/plans/2026-11-26-bench-sim.md)。
- **后续（M1，未开始）。** 同请求追 `preorder` 前后、`generate_source` 入口及运行／刷新输出，再交付可查询的 `graph.json` 和离线交互报告。先证实一段计算在无需求时能从 `.si` 发射中跳过，按拍对照，再测实机吞吐。
- **历史结果别混用。** 早期未验工作负载的读数无效；带镜像短窗 [不能分辨 +0.56% 与波动](notes/2026-11-20-hardware-ir-loaded-ab.md)。更晚的私有长窗和正式未接入停点见 `feat/tc-demand-regions@d812dd6:docs/status.md`。
