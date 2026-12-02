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

私有 RV32IM 在 PID 62284 加载四开的机器码，入口为 `0x58a0`。两次采样相隔 21.000061 秒，共推进 1,208,441,071 拍，折合 57.54 Mtick/s。暂停、复位后重新核对 RAM，拍号回到 −1。CPU 19 的 12 次原序基线均超过预注册的 2% 尾段波动上限，有效配对为零，四开相对提速仍待有效对照。[实机运行收据](../../tmp/shared-run/high-concurrency/release-live/diagnostic-four-result.json) · [基线样本及复跑命令](../../tmp/shared-run/high-concurrency/release-live/checkpoint.md) · [此前单开除法的实测](2026-12-01-rv32im-division-live-ab.md)
