# SDK 实机测试工具接手 · 2026-12-08

从 `tmp/general-2207/live/{measure.py,run_final.sh,audit_abba.py,make_counter_lanes.py}` 移交了实际控制、测量和取证判据。固定板名、样本目录、候选提交、临时 SDK 二进制和用户 ROM 均未成为工具默认值。[从零构建与操作](../../tools/resident_board_control/README.md)

| 验证 | 原始记录（本机 `tmp/sdk-bench-build/`） |
|---|---|
| rand-1 原厂/simplexc ABBA，四个独立 PID、同一初态、无回退，离线复算输出与原报告逐字节一致 | `ab-rand-03/{suite,summary}.json`、每轮 `adoption.json`，复算 `ab-rand-03-audit.json` |
| 手动 RV32：核原配 85,052 字节 ROM、活动取指、暂停和复位后 RAM/PC | `rv32-01/01-A/{initial,program,actions,post-reset}.json` |
| 从固定 SDK 提交重建 loader/CLI，用新生成的计数器板复跑 `capture → run → audit`，实际 SI 报 48 个元件 | `generated-counter-capture/01-A/board.si` 与 `generated-counter-run/summary.json` |
| 原有 SDK 单板控制入口回归：旧独立 recorder 充当私有 `compile.dll`，运行、暂停、复位均成功 | `controls-regression/{visits,actions}.json` |
| 手动 RV32 离线回放：原厂与 A/B 语义 25 行完全相同，CPU15 上两对各 5000 万拍；另用同长度全零 ROM，未进入计时即拒绝 | `offline-rv32-02/{plan,result}.json` 与 `offline-rv32-zero-01/semantic-ref/stderr.log` |
| 共用离线宿主命令后，原有 rand-1、byte_lsr 判据保持通过 | `noncpu-regression/result.json` |

离线宿主从 `tmp/general-2207/holdout/holdout.py` 与 `tmp/route-2321/region-blind/replay.py` 中提炼，独立于这些实现和板名。[离线入口](../../simplexc/tools/bench_cpu_replay.md)仍要求有同源的预编译产物。实验特定的输入快照、IR 改写与编译脚本不迁入设施。

这些数字只用于验设施。没有重新评测候选发布档，也没有验证多关卡切换或先前 Win95/PAL 的配对失败已经解决。`sha256sum -c tmp/sdk-bench-build/source-before.sha256` 复核仓库 `opt.ini` 和输入存档未改。
