# 自动硬件 IR：载入原存档 RAM 镜像后的实机 A/B

**主结论：隔离环境里确认执行了原存档程序。自动产物在 `rv32im-1119` 上测得 46.737 → 46.997 MHz（+0.56%），但这组测量不能把差异和运行波动区分开，不作为提速证据。** 之前没验 RAM 镜像的读数也不作为实际程序吞吐证据。

- 缺失原因：正式存档与隔离副本的主 RAM `7069020504170261741` 都是 `ini_file`，但原接线只拷了板、依赖和一个无关的 `bin/rv32i_mulhprobe.bin`，没复制 `sandbox/7069020504170261741.bin`；旧隔离档实际留下 0 字节的伴随文件。仅靠电路源码与机器码匹配，不能判定加载了程序。
- 修正：只读保存原板 `sandbox/` 中三个按永久内存 ID 命名的文件，用独立 `home-rv-image`；每轮重放到隔离 Sandbox。主 RAM 镜像为 85,052 B、SHA-256 `280e00e2f6b963d0ed95157b357da605465e74a3bb39950b9595a9d8197c47a9`。`rv32_image.py` 在 F6 前根据本次源码中的地址读取私有进程的复位值和活动 RAM，完整镜像逐字节等于预期且非零；结束时至少观察到 22 个不同镜像内 PC、19 个不同非零取指字。空镜像或活动 RAM 不匹配直接拒绝，不发送运行键。
- 实机 A 是原 `simplexc`，B 使用自动 19 区域 + 3 个冲突证明的完整产物（见 [混合执行对照](2026-11-20-hardware-ir-regions.md)）。只有当前会话的图、源码通过验明，且外部 CLI 基线逐字节等于 DLL 在游戏内编出的基线，私有壳才接收 trial 的长度/入口/摘要；缺失或不符仍用原编译产物，此轮不会算 B。每轮跑分前复核已装载产物字节，不跨进程复用地址。
- 复跑：`TC_RUN_AUTO=1 bash tmp/route-validation/live/fixture/run_bus_arms.sh <新系列> ABBA`，另跑 `BAAB`。build `25294874`，八个独立私有 PID，每轮约 9 秒取 7 个正样本（丢前 2），无暂停式热点采样。相邻配对 `+1.44% / +1.10% / +1.45% / -0.29%`，配对中位数 `+1.27%`；4 轮各组中位数之比 `+0.56%`。保留区别，不把启动间波动隐藏在单个数值后。原始 56 点在 `data/freq/rv32im-hardware-ir-with-image-ab-2026-11-20.jsonl`；每轮日志、实际产物和当次 IR 在 `run.hwir-loaded-{abba,baab}-*` 与 `auto.hwir-loaded-{abba,baab}-*`。
- 实际镜像的离线对照：`check_image_full.py auto.hwir-loaded-abba-2-B <baseline|trial> rv32-image-assets`；`image-baseline.trace` 与 `image-trial.trace` 完全相同，覆盖 6 个状态/PC 检查点直到 cycle `65536`，不等于实时外设完整等价。未改正式安装、玩家存档或原始镜像。残留的 `hwir-auto-*` 日志是发现镜像缺失前的接线试验，不进入本次汇总。

本记录仅证明接线和工作负载身份。暂停新的 A/B；后续优先级见 [硬件 IR 选型方向](2026-11-21-hardware-ir-decision-direction.md)。
