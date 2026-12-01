# RV32IM-11-19 按需除法：受控实机 AB/BA

**固定 SI、simplexc/O2 和宿主调度时，`--division-demand` 的实机配对中位增益为主频 `+3.711102%`、实际拍速率 `+3.711432%`。两项 4/4 对同向，均过 2% 噪声带。** 结论限于私有 build `25294874`、这份板与 RAM、自然前台和固定主导线程到逻辑 CPU 19 的测量条件。B 臂四轮的绝对读数中位数为 48.759 MHz／48.735 Mtick/s，未达 100 MHz；默认选择、代表性非 CPU 实机回归和完整 `mode_run` 接入仍未验收，开关保持关闭。

| 顺序 | A（原序）／B（按需除法） | 原序形状：字节数／入口 | 主频 / 实际拍速率 |
|---|---|---|---:|
| AB | run-01／run-04 | 24348／23296 | +4.431% / +4.432% |
| BA | run-08／run-07 | 24348／23296 | +3.552% / +3.533% |
| AB | run-09／run-18 | 24412／23392 | +3.369% / +3.360% |
| BA | run-20／run-19 | 24412／23408 | +3.870% / +3.890% |

- B1 `aa-hotcpu19-v1` 有 4 对同形状有效配对。首轮新 A 对最近同形状有效 A（基线 run-10）的漂移为 −0.899%／−0.947%，均在 2% 内。候选和对照每轮使用当时同请求的新鲜源；B 只加 `--division-demand`。核对同请求身份、活动 RAM、实际 JIT 入口和机器字节，编译器与 JIT 的 8 字节 Nim 头只允许所有权标记差异。[A/A](../../tmp/shared-run/formal-bench-persist/aa-hotcpu19-v1/aa-result.json) · [预注册](../../tmp/shared-run/formal-bench-persist/ab-hotcpu19-v3/preregistered.json)
- 不沿用首批的那一对。新批先固定 AB/BA/AB/BA 和 20 次尝试上限。10 轮在 F6 前因对内原序产物的长度或入口不同拒收，2 轮 F6 未进入运行态；12 轮均未采样，每次换新私有进程，不补发同一按键。其余 8 轮均通过，原有稳态门槛不变。[分诊与旧批](2026-12-01-bench-resume-diagnosis.md)
- [最终收据](../../tmp/shared-run/formal-bench-persist/ab-hotcpu19-v3/ab-result.json) SHA-256 `ebf9e9b6adcade32ce8df34299430e2819d6614fad773c1ce4ccfb7ba7161953`。从每轮 `samples.json` 独立复算 +15–45 秒窗内 31 点主频中位数及首尾 `Δcycle/Δt`，按表配对计算 `B/A−1`，再取四对中位数。复核八个 `artifacts/trial.bin` 与 `capture/` 的加载字节，并验证两臂形状及所有被拒轮无 `samples.ndjson`。收尾无私有游戏进程或控制锁。

采集驱动为持久工作树 `../.wt/tc-toolkit/bench-owner-v2` 中的 `tmp/shared-run/formal-bench-persist/src/{thread_aa,thread_ab_match}.py`，镜像在[证据目录](../../tmp/shared-run/formal-bench-persist/)；`collect_thread_aa.sh 3 ab3` 最多尝试三次，现有批已完结，复跑须新建独立批次。不可沿用旧 PID 的绝对地址。不以这份单候选结果外推整套生成器收益。
