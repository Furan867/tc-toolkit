# 私有 simplexc 四项优化试用 · 2026-12-02

代码版本 `2961754`。编译器能根据实际读者跳过无需求的乘除，证明多个驱动不会同时启用时简化总线累积，并把逐位复制化为整字掩码。四项规则由同一份类型化代码驱动。默认配置保留原序。

在私有副本已有的 `opt.ini` 中，将 `[opt]` 的 `compiler` 选为 `ours` 或 `ours_with_fallback`，逐项设置下列开关。每次编译请求重新读取配置。要恢复原序，将四项设为 `off` 并触发新的正常编译请求。

```ini
[opt]
compiler = ours_with_fallback
exclusive_buses = on
fold_bit_broadcasts = on
division_demand = on
multiply_demand = on
```

普通 DLL 的 16 种开关组合均与对应 CLI 编译产物及入口一致。固定 RV32IM 真实 RAM，四开产物运行 262,144 拍，五个提交点的 PC、指令、寄存器和七个内存区摘要均与原序相同。诊断 ROM 的 18 个逐拍提交点也一致。[冻结 DLL、CLI 及复跑命令](../../tmp/shared-run/high-concurrency/four-hir/handoff.md)

私有 rand-1 首开已核对板身份、编译产物和实际 JIT。同一份实机 SI 四项均未命中，四开与四关的机器码、入口和跳板表逐字节相同。主线 `f297560` 的观察器验证第 0–3 拍的反馈提交和输出缓存，并在刷新后核对两路线值。45 秒实机轮的显示频率为 10,059.465 Hz，实测 9,992.442 拍/秒，接近存档设定的 10 kHz。全速待测。首开保存差异和下一轮复跑参数已归档。[产物校验](../../tmp/shared-run/high-concurrency/noncpu-live/first-si-check-oFJcDe/verified.sha256) · [相位与实机读数](../../tmp/shared-run/high-concurrency/noncpu-live/phase-check/README.md)

私有 RV32IM 在 PID 62284 加载四开的机器码，入口 `0x58a0`。诊断测得 57.54 Mtick/s，每拍约 17.38 ns。活动 RAM、暂停和复位通过。旧 CPU 19 和 CPU 18 两批的 21 轮原序都超过尾段波动上限。另起的 CPU 18 批使用 45 秒采集和 +15…45 秒双读数，将尾段极差和趋势保留作诊断，以四对新 A/A 的整窗读数确定 2.000% 和 2.385% 的两项噪声带。

固定窗批完成三对 AB/BA，三对都超过各自噪声带。配对增益中位数为主频 +32.626%、实际拍率 +32.915%。实际拍率的 A、B 臂中位数分别为 42.307、56.171 Mtick/s。20 次启动中有 13 次原序机器码形状不匹配，末轮未识别到稳定的主导仿真线程，缺一对完成四对验收。B 臂每拍约 17.80 ns，100 MHz 检查点需约 10 ns/拍。[四开诊断](../../tmp/shared-run/high-concurrency/release-live/diagnostic-four-result.json) · [固定窗预注册与复跑](../../tmp/shared-run/high-concurrency/release-live-window/README.md) · [三对数据](../../tmp/shared-run/high-concurrency/release-live-window/ab/result.json) · [独立复算脚本](../../tmp/shared-run/high-concurrency/audit_fixed_window.py)
