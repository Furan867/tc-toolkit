# RV32IM 设备效果与 refresh 边界

取证对象为 build `25294874` 下 `tmp/si-feedback/rv32im-v6-02/request` 的 request 2。其 `.si` SHA-256 为 `959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950`。发射顺序来自同请求的 `emit_run_after` 前缀。原生下标数组正文未保存。暂存的 `architecture/Default/circuit.data` 由计划摘要绑定，8 条记录按 kind、永久 ID、坐标、朝向和根实例匹配。

## 动作和边界

| run 顺序 | run 效果及参数 | refresh 发射 |
| --- | --- | --- |
| #63 `com_halt` | 未连接输入 `net=1,bits=0`，守卫恒假。文字 `到达断点` 来自存档第二个字符串。 | 空 |
| #44 `com_time` | `max(old, U64 last_time + U64(cycle - cycles_at_start) * nanos_per_cycle)` 推进已有 U64 时钟并发布 `vid1022`。 | 从已有时钟写 `1022/1030` |
| #21 `com_screen` | U1 `1054` 守卫，U8 `1092` 行号限至 7，把 U24 `1094` 零扩成 U64 写入 `3058 + row*8`。 | 空 |
| #20 `com_screen` | U1 `1859` 守卫，U8 `1110` 行号限至 7，把 U24 `1102` 零扩成 U64 写入 `2946 + row*8`。 | 空 |
| #57 `com_halt` | U1 `2003` 守卫，先 `set_error(非法访存)` 后 `halt()`。 | 空 |
| #43 `com_keyboard` | 保存配置 `(1,)` 选择坐标队列。U1 `2057` 高且有条目时消费一条。`2060/2062/2064` 发布待取、按下、键值，运行缓存写 `3206`。 | 从 `3206` 发布三个缓存输出，各写两份 |
| #75 `com_halt` | U1 `2133` 守卫，先 `set_error(halt)` 后 `halt()`。 | 空 |
| #70 `com_halt` | U1 `2135` 守卫，先 `set_error(Good)` 后 `halt()`。 | 空 |

屏幕记录 `+0x58` 是 bank 起点，`+0x70` 是末行地址。键盘的 `+0x70` 对应缓存地址。原 run 键盘的 `else` 路径从生产者索引重新读未掩码的 U16 计算待取引脚，缓存仍采用首次比较的掩码索引。读索引加 8 后按 U16 存回，下一拍读取时才按 `0xfff` 掩码。

`halt()` 修改当前 burst 的目标与退出标记。函数返回后本拍继续，后续效果与状态写仍按原序执行。发射结束之后的 `cycle += 1` 提交该拍。burst 外发布 `sim_cycle`，再调用按 `in_scope` 存在的 `on_ui_update`。限速等待会在临时减一的 `cycle` 下调用 `mode_refresh`，等待外层的下一条命令前也调用 `mode_refresh`。整段归档的 refresh、外围和其它 run 动作保留原字节。

## 原生证据

用归档 `game/Turing Complete.exe` 复算 SHA-256 `8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21`，再从 `0x140534a60` 取按 kind 索引的相对跳表。四个入口均比较 `[r13+0x18]` 与零。`87 → 0x140232574`、`91 → 0x14023090d` 的非零分支进入通用收尾 `0x140227e30`。`92 → 0x1402308b1` 的零分支进入 `0x140245b77`，`93 → 0x14022f31b` 的非零分支进入 `0x14024567d`。两个模式的调用实参及前缀定位见 [同构建生成证据](2026-12-01-si-generation/evidence.md#A-调用边界与生成外围)。

原生表现层 `update_state_stream` 在 `0x14047f19b` 调 `redraw_screens`，在 `0x14047f31e` 调 `redraw_keyboards`。屏幕巡检 `0x14047b7eb/7fe` 调状态索引查询和 `sim_state_read_u64`。键盘巡检 `0x14047d82a/85c` 选队列指针，在 `0x14047d893` 调 `simulator_get_first_queued_keys`。后者在 `0x1402f2d3e/54` 取两个索引，以局部下标读取队列并把结果写给调用者。可用 `objdump -d --start-address=0x1402f2d20 --stop-address=0x1402f2ed0` 对照队列指针的只读访问。该巡检由原生表现层调用。生成的 `mode_refresh` 只发布已存缓存。

## 离线判据

从仓库根运行以下命令。`--work` 使用新目录，原始记录、逐拍 JSON、双方 SI 和机器码均写在该目录。封版收据位于主树 `tmp/shared-run/release-effects/`。

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
PYTHONPATH="$tc_main/tmp/pydeps" python -X utf8 -B native/si/check_device_effects.py \
    --run "$tc_main/tmp/si-feedback/rv32im-v6-02" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --work tmp/shared-run/release-effects/recheck-effects
```

候选重发射八个设备动作。键盘 #43 和紧随其后的打包 #45 使用同一张图，三个键盘发布针直接进入 #45。固定 simplexc/O2 编译完整归档。自然路径双方到 `sim_cycle=4`，变动页和完整区段摘要一致。

强制路径各自运行完整原档和候选。四组分别触发 #57、#75、#70 以及同拍触发 #75 和 #70。逻辑拍 2 触发，双方均提交到 `sim_cycle=3`。诊断依次是 `非法访存`、`halt`、`Good`、`Good`。#57 在键盘消费前停机，本拍仍提交游标 `8`、缓存 `0x17e00`、打包值 `0x17e` 和后置 #690 的状态 `0x12345603`。带离线观察回调的一组从回调读回缓存和 #690 状态。停机后的 refresh 发布最后时钟和键盘缓存，队列游标保持 8/16。两屏分别覆盖启用与禁用和行号上限，时钟覆盖推进和估算较小时保持旧值。

删去 #57 的 `halt()`、忽略屏幕 enable、移除观察回调、删去 #690 状态写，四份突变均触发独立轨迹判据。图计划拒绝删除任一投影设备效果。拒绝用例覆盖错误构建、未知键盘配置、未知边界、错误端口宽度和错误阶段。

归档父件的回归使用既有离线合流判据，覆盖 RV32IM 网 2880 的 #208 提前读值和父 #16 结算，并比较候选与参考的冲突及整页状态。

```sh
PYTHONPATH="$tc_main/tmp/pydeps" python -X utf8 -B native/si/check_guarded_drives.py \
    --counter "$tc_main/tmp/si-feedback/counter-v6-02b/request" \
    --rv32im "$tc_main/tmp/si-feedback/rv32im-v6-02/request" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --work tmp/shared-run/release-effects/recheck-guarded
```

动态证据限于该构建的归档接线和坐标键盘配置。#63 的输入在归档中断开，只覆盖恒假支路。父件冲突由独立夹具触发。真实 UI 渲染、其它队列或接线形态、生产采纳和完整原生顺序均待验。
