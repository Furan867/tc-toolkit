# 按需除法实机通过后的下一批证据 · 2026-12-01

## 候选增量：在按需除法上叠加符号位广播折叠

同一 RV32IM request 2 归档 SI、同一 B1 冻结的 `3419acb8…` simplexc/O2。对照只开 `--division-demand`，候选再加 `--fold-bit-broadcasts`。两臂均命中一组门控除法，完整产物从 24476 降至 24348 字节。启动五拍符合独立指令推导且两臂逐拍相同；真实 RAM 262144 拍和诊断 ROM 18 拍的提交点、PC/取指/下一 PC、32 寄存器与七区摘要相同。对同一输入另外导出未插桩 COFF，产物仍与回放的 bin 逐字节相同。`objdump --disassemble=tc_main` 的静态指令行 4399→4381，其中 `imul` 17→11、`div` 仍为 5 个站点。[反汇编](../../tmp/shared-run/flag-pair-native-ElY6bc/) 这不是每拍执行次数，也不用于推算实机增益。

[复跑包装](../../tmp/shared-run/check_rv32im_flag_pair.py) 复用 `simplexc/tools/check_rv32im_archive.py` 的原版宿主、RAM 身份和独立期望。`TC_FLAG_PAIR_ORIGINAL='--division-demand'`、`TC_FLAG_PAIR_CANDIDATE='--division-demand --fold-bit-broadcasts'`，`--candidate` 传同一份 `--archive` 下的 `request.si`，分别不传窗口、传 `--commit-window archive`、传 `--commit-window diagnostic`。编译日志含实际 CLI 参数和输入摘要。[启动](../../tmp/shared-run/flag-pair-WoU2Jj/) · [RAM](../../tmp/shared-run/flag-pair-2L7BBC/) · [诊断](../../tmp/shared-run/flag-pair-V1LltI/)

## 非 CPU 负载盘点

| 候选 | 可用证据 | 位置 |
|---|---|---|
| 小反馈板 `home-small` | 已有三次真实私有参考基准，只有约 3 秒的窗口，约 10 kTick/s 的原设置；适合更换板与控制链冒烟，不能替代全速性能对照。 | `tmp/bench-sim/feedback-live-01`–`03` |
| `ir-dynamic` | 能核动态冲突第 1 拍停机和该拍提交，天然不能连续采 45 秒。 | [副作用检查](2026-11-20-hardware-ir-stage1.md) |
| `ir-dense` 八路反馈 | 保存档和同请求 SI/图在；相同 O2 下按需除法开关的 bin、入口、stubs 逐字节相同。启用产物用独立模型复核 20 个检查点，状态与回放全等。可代表「预期不命中」行为，不可当候选可提速负载。 | [编译及独立回放](../../tmp/shared-run/division-dense-w6QXeQ/) |
| Counter request 4 | 自检只有 383 拍；适合回放、边界与整请求回退负例，不能用现有执行协议替代 45 秒正式窗。 | [当前验收](../status.md) |

下一步为代表性非 CPU 的正式试验选择持续有实际数据变化的负载（例如多路过滤、混合逻辑与状态更新，原编译器不能折叠成恒值），确认私有板、资产和可长跑设置后重新预注册。已有证据不足以启用默认优化。对 RV32IM 的后续测量，拟用已验除法版本作增量对照；若对照产物改变，重校 A/A，不用原版与除法的 `2%` 噪声带替代。侧重 MUX、共享驱动与未消除的后端开销，需当前加载产物的证据，不能复用未验活动 RAM 的旧热点比例。
