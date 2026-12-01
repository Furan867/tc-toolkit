# 目标构建的 run 模板覆盖

目标为 build `25294874`，EXE SHA-256 见 `reviewed_build`。PE 跳表有 kind `0–104`，地址与别名见原始清单。跳表证据只确定 kind 到跳转目标的映射。每一项的动作和行为需要同请求证据。[构建约束](run_templates.cc) · [dispatch.tsv](../../docs/notes/2026-12-01-si-generation/dispatch.tsv) · [跳表取证](../../docs/notes/2026-12-01-si-generation/evidence.md#d-上下文端口与跳表)

## 已验的模板形态

首批的 12 个 kind 来自 Counter request 4 的记录与端口。`build_run_graph` 按 `emit_action` 选择模板。`check_counter_run_bridge.py` 验证两臂各 383 拍的输出、`output_is_z`、回放、缓存、状态、最终提交及 run 外字节。动作审计独立核对归档的空动作、回放、缓存和提交、总线结算、打包及输出顺序。[模板实现](run_templates.cc) · [归档判据](check_counter_run_bridge.py) · [复跑命令](README.md#counter-request-4-归档复跑)

| kind | 模板 | 已验形态与判据 |
| ---: | --- | --- |
| 0 | `none` | 零永久 ID、零端口。归档动作审计 `EMPTY`。 |
| 2 | `on` | U1 常量进入 Counter 运算。另有常量字节图的连线及图发射判据。 |
| 3 | `not_bit` | U1 取反参与 Counter 增量，检查输出、缓存和提交的逐拍轨迹。 |
| 10 | `xor_bit` | U1 异或参与 Counter 增量，检查输出、缓存和提交的逐拍轨迹。 |
| 12 | `switch_bit`、`emit_switch` | U1 使能、数据和输出。Counter 的 `BUS` 审计核对尾部顺序。归档单驱动和合流见下节。 |
| 16 | `maker_bit_8` | 八路 U1 打包为 U8。`PACK` 审计核对归档生产者，发射检查核对按需臂。另有常量字节图的连线判据。 |
| 17 | `splitter_bit_8` | 旧态 U8 拆八位参与 Counter 增量，检查输出、缓存和提交的逐拍轨迹。 |
| 42 | `mux` | U1 条件选择两个 U8。`Set=0/1` 两种路径都进入逐拍比较。 |
| 55 | `delay_line_word` | 同一永久 ID 的正负记录成对。`DELAY` 审计和逐拍轨迹核对旧态读取、U8 缓存和晚提交。 |
| 60 | `level_input_1_pin` | 关卡 `Set` 和回放绑定。`REPLAY` 审计和逐拍比较。 |
| 61 | `level_input_word` | 关卡 `Value` 和回放绑定。`REPLAY` 审计和逐拍比较。 |
| 69 | `level_output_word` | U8 `output` 和固定低 `output_is_z`。`OUTPUT` 审计和逐拍比较。 |

常量字节图和改板名后的归档包分别验证直接入口及离线桥。边界缺证和额外读者限制按需移动。状态版本、请求身份、缺失网读者和传输版本均有拒绝用例。[直接入口测试](run_templates_test.cc) · [离线桥负例](counter_run_bridge.cc)

第 2 批核对 `tmp/si-feedback/rv32im-v6-02/request` 的 RV32IM request 2，源码 SHA-256 为 `959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950`。复核时执行 `python -B tools/circuit_graph.py report <request> --board rv32im --out <new-dir>`，按 kind 在 `graph.json` 中定位全部 36 条记录，对读 `ports`、`nets` 及 `source_lines.components` 所指的 `request.si` run 原语句。下表的网号按端口顺序排列。所有输入、输出都是 U1，记录的输出 pin 都为 0，输入 pin 从 0 连续编号。原语句的输入 `U1` 转换在已定宽输入上是恒等转换，结果按 U1 发射。[真值表和拒绝判据](run_templates_test.cc)

| kind | 模板 | 记录数 | 代表记录与 run 行 | 输入网 → 输出网 | 结果 |
| ---: | --- | ---: | --- | --- | --- |
| 1 | `off` | 4 | 630，6594 | 无 → 410 | `U1 0` |
| 4 | `and_bit` | 19 | 373，7075 | 760、764 → 766 | U1 AND |
| 7 | `or_bit` | 5 | 363，8232 | 1513、1509 → 1517 | U1 OR |
| 8 | `or_3_bit` | 1 | 384，7140 | 790、788、784 → 792 | 三输入 U1 OR |
| 9 | `nor_bit` | 7 | 571，7120 | 768、782 → 784 | U1 OR 后按 U1 取反 |

这 36 条记录的端口原值 `state` 均为 0，每个输入网都找到驱动，每个输出网都找到读者。缺端口、无驱动或无读者、无效位宽、非 U1 与未核共享驱动由入口拒绝。OR 记录 198 的输入网 2860 有七个开关驱动，沿用已结算网的读取规则。M2 在记录 198 的输出网 2875 同时列出父记录 16 的端口，原 run 行 10285 由记录 198 定义该网。父件别名适配和实际非开关共享驱动仍待单独验证。

## U32 算术模板

同一 RV32IM request 的 M2 图给出以下端口。输入各有单一驱动，输出各有一条驱动。`mode_run` 的 U32 转换确定操作数和结果宽度。`/` 和 `%` 沿用 simplexc 的 [U-L8 除零语义](../../docs/facts/semantics.md#u-l8-是扩到-64-位后逻辑右移再截断移位量按-w-取模除零不-trap)。

| kind | 记录与 run 注释行 | 输入 pin0、pin1 → 输出 pin0 | 结果 |
| ---: | --- | --- | --- |
| 32 | 531，9868 | 1901、2387 → 2419 | 商 |
| 108 | 532，9850 | 1901、2387 → 2395 | 余数 |

同请求的延迟对 64/689、211/690 依次读取 U32 旧态、写 U32 缓存和晚提交 U32 新态。见 run 行 7476–7478、7650、7355–7357、10317。模板测试用一个延迟对串接两个算术模板，核对端口顺序、各槽四字节访问和全页结果。[复跑命令](README.md#自动按需规划复跑)

## RV32IM U32 NEG 与 MUX

以 `services.si_archive.export_run_archive` 读取 RV32IM request 2，并与 `services.circuit_graph.parse_archive` 的 `ports` 逐项对比。下表按 run 注释行排序。NEG 的输入 pin 0 和输出 pin 0 均为 U32。MUX 的输入 pin 0 为 U1，pin 1、pin 2 和输出 pin 0 均为 U32。

| kind | 记录 | 输入网（pin 顺序）→ 输出网 | 原 run 表达式 |
| ---: | ---: | --- | --- |
| 29 | 524 | 1881 → 1889 | `U32 (- (U32 vid1881))` |
| 42 | 525 | 1899、1881、1889 → 1901 | `U32 (U1 vid1899) & 1 == 0 ? (U32 vid1881) : (U32 vid1889)` |
| 29 | 529 | 2363 → 2373 | `U32 (- (U32 vid2363))` |
| 42 | 530 | 2383、2363、2373 → 2387 | `U32 (U1 vid2383) & 1 == 0 ? (U32 vid2363) : (U32 vid2373)` |
| 29 | 536 | 2395 → 2403 | `U32 (- (U32 vid2395))` |
| 42 | 537 | 1899、2395、2403 → 2411 | `U32 (U1 vid1899) & 1 == 0 ? (U32 vid2395) : (U32 vid2403)` |
| 29 | 534 | 2419 → 2427 | `U32 (- (U32 vid2419))` |
| 42 | 535 | 2385、2419、2427 → 2435 | `U32 (U1 vid2385) & 1 == 0 ? (U32 vid2419) : (U32 vid2427)` |

这些端口 `state` 均为 0，所列网各有一个驱动和至少一个读者。NEG 结果按模 \(2^{32}\) 取负。MUX 在条件为零时选 pin 1，为一时选 pin 2。U8 和 U32 都要求两臂与输出同宽。断开端口、混合宽度和未核实的多驱动仍由入口拒绝，见 RV32IM MUX 记录 397、523、214 的不同形态。`word-cascade` 按 run 中 MOD→NEG→MUX、DIV→NEG→MUX 的顺序发射，离线执行 simplexc/O2 产物，核对固定输入两种选择下的整页结果。[复跑命令](README.md#自动按需规划复跑)

## RV32IM 静态切片 `kind 101`

首批 50 条为单驱动、同网两侧位宽一致的 `U32 → U1/U8`。输入和输出取同请求的 `in0/out0`，输出宽再核对记录 `+0xe0`。`SavedStaticIndexerBinding` 携带按父实例绑定的存档设置原值，以请求身份、记录下标和永久 ID 绑定。`+0xa8` 给设置项数。`+0xb0` 是进程地址，离线无法通过它读取偏移。[存档绑定证据](../../tmp/shared-run/slice-followup-szoQq9/slice101-offline/evidence.md)

模板接受 `0 ≤ offset ≤ 32 − output_bits`，把 U32 逻辑右移后截取低位。44 条 U1 覆盖位号 0 至 31。6 条 U8 的偏移为 0 或 12。独立夹具从存档配置生成候选，用原 SI 语句和已核向量作对照。固定 simplexc/O2 的候选与原语句各核对 50 × 35 个输出及整页。交换 #90/#91 的八字节设置再解析并发射，只有对应两条在 `bit_0`、`bit_15`、`mixed` 三组与原结果不同。

```sh
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
python -B -X utf8 native/si/check_slice101.py --main "$main" \
    --cli "$main/simplexc/build/simplexc_cli.exe" --work tmp/shared-run/slice101-check
```

其余 82 条先按端口位宽、驱动数和偏移方向分组，逐组补离线对照。负偏移先验证实际左移与截断，例如 #11 的 `U5 → U8` 偏移 `-2`。其他位宽先验证窄存储位宽与移位量掩码，例如 #49 的 `U64 → U32` 偏移 `32`。[移位语义 U-L8](../../docs/facts/semantics.md)

## RV32IM 配置针与探针

`117` 的 13 条记录全部通过共用族入口。`in0` 是运行时数据，`in1.bits` 与记录 `+0xe0` 同为输出宽度，`in2.bits` 是位号。配置针只连接 kind `90` 或 `94` 的 `out1`。3 条从 U32 取一位，10 条从 U64 截取低位。交换 #249、#257 的偏移只改变这两条的输出。

`94` 的 3 条记录的两个输入均断开。原生生成器 `0x14022f2a1` 读取记录 `+0xe0` 的值 1，以 U64 发布 `out0`。`out1` 只为 `117.in1` 提供 U1 形状。两族共 16 个输出各核对 84 组数值及整页。

`85` 的 6 条和 `51` 的 1 条均为 early 空动作，在共用空动作夹具内独立核对 run 与 refresh。kind `85` 的数据针实际为 U4 或 U32，kind `51` 的 `in0` 实际为 U32 且 `in1` 断开。整请求网 990 把 maker #80 的发布接到 #78 的被动汇编探针。向探针的 run 或 refresh 归档正文加语句后，该边界被拒绝。[复跑命令](README.md#rv32im-配置针与探针复跑)

## RV32IM 同宽 U32 位运算

`18/19/20/23` 的 NOT、OR、AND、XOR 复用定宽位运算。RV32IM request 2 的单驱动 U32 形态共 8 条，10 组输入的 80 个输出及周边状态均与参考一致。六条 U7 AND 与一个多驱动 XOR 另验。[复跑](../../tmp/shared-run/parallel-opt-review-aQ2549/word-logic.log)

## RV32IM U32 比较与移位

`26/27/28/33/34/37` 覆盖本板批次中的 9 条比较与移位。合并后连同 8 条位运算共 170 个结果和整页状态相符，#400 的真值用例保留 #399 的输出依赖，错符号与全宽 ASR 产生 4 和 2 项差异。[复跑](../../tmp/shared-run/lead-family-review/word.log)

## 归档开关与合流

[归档复跑](README.md#开关与合流的归档复跑)覆盖 Counter request 4 的 27 个 `com_switch_bit`（kind 12，6 根网）和 RV32IM request 2 的 33 个 `com_switch_bit`、23 个 `com_switch_word`（kind 25，25 根网）。七根单输出网也使用 tag 1 的累积与结算。RV32IM #241 和 #243 分别把 U24 和 U1 数据转成 U32 后贡献。各臂分别核对 Counter 227 张、RV32IM 258 张整页，涵盖 OR、AND、有效性、缓存写和冲突时的观察值。

- 网 2154 按序合流 `54 → 56 → 55 → 28 → 3`。后两项的缓存槽取自原生 `record+0x70/+0x78`，无条件提交，最后一次缓存写先于冲突检查。#290 在检查之后读值。
- 网 2880 的 #208 在两次贡献之后、父 #16 执行尾部之前读值。其他读取也按原生端口和观测顺序绑定。构图拒绝缺失或错序的贡献，以及无绑定的尾部前读取。U1 冲突后提交同拍输出由 `check_run_bus.sh` 独立复跑。

## RV32IM 状态对

`check_state_pairs.py` 枚举 RV32IM request 2 的 kind 13/39/55 全部八条记录，按 kind、正负永久 ID 和观测阶段闭合为四对。四条早记录的 `+0x58/+0x70` 为现有状态和 refresh 缓存偏移，适配器用同请求的两段源码对照。晚记录的同字段不作槽偏移使用。

| kind | 早/晚记录 | 槽 state/cache | 晚段网（pin 顺序） | 早态输出与读者 |
| ---: | --- | --- | --- | --- |
| 13 | 216/691 | U1 3279/3280 | 916 | 918 → #217 → #219 |
| 55 | 211/690 | U32 3271/3275 | 2902 | 930 → #214 |
| 55 | 64/689 | U32 3239/3243 | 1120 | 998 → #65 探针 |
| 39 | 50/688 | U32 3230/3234 | 2145、1038 | 1014 → #56 |

`#217` 在 `#691` 提交后读取 `#216` 的发布值。`#214` 读取 `#211` 的发布值并产出 `#689` 的晚写输入。固定 O2 的各臂经过归档正文与独立数值整页对照。配置式状态元件、其他寄存器位宽和原生顺序数组仍缺验收。 [复跑命令](README.md#rv32im-request-2-状态对离线复跑)

## RV32IM RAM、load 与 store

固定 RV32IM request 2 的 17 条 RAM 族记录通过离线对照。输入角色来自同请求端口。RAM 记录 `+0x138` 给字节容量，`+0x140` 区分顺序或倒序，`+0x148` 与相同永久 ID 的 `#DATA_*` 指针交叉核对。load/store 记录 `+0x128` 关联 RAM 表下标，`+0x118` 核对该 RAM 容量，`+0xe0` 核对数据位宽。load 的 `+0x70/+0x78` 给缓存的字节偏移和长度。`in0` 选通，`in1` 是地址，store 的 `in2` 是数据。需要选项端口保持归档中的悬空形态，辅助 U8 连接仅绑定 RAM 身份。

| kind | 记录 | 原 run 效果 |
| ---: | --- | --- |
| 118 | 1、4、24、25、83 | RAM 区域绑定，run 与 refresh 动作为空。 |
| 54 | 2、3、8、9、28、37、84 | 地址截断及 offset 回放，读取当前 RAM 版本，按选择贡献总线，无条件写 U32/U64 缓存。保留的 refresh 读该缓存。 |
| 56 | 5、10、26、27、85 | 选通时提交 U32 数据和边界清零，建立 RAM 后继版本。倒序写的 U32 减法在转成 Int 前回绕。 |
| 25 | 54、56、55 | 与 load 28、3 共用总线 2154。按 54→56→55→28→3 贡献，3 写完缓存后结算和触发冲突诊断。 |

夹具对照原 run 块和固定 O2 的共用图发射，两臂执行保留的 refresh。整页判据验证 RAM、缓存、地址回放、2154 下游读者、总线冲突和冲突拍提交。[复跑命令](README.md#rv32im-request-2-ram-离线复跑)

## RV32IM 常量族

RV32IM request 2 的 `off`、`on`、`constant`、`static_value` 分别有 4、10、40、13 条。前两种发布 U1。`constant` 取同请求 `+0xe0` 的位宽和存档 `settings[0]`，发布该 64 位设置的低 `width` 位。`static_value` 以父实例 `custom_explicit_word_sizes` 中的子件永久 ID 定位设置，发布 `out0` 的 U64。归档中 `out1` 只接 `117.in1` 或 `117.in2`，其位宽等于覆盖值。#248 对应根板父实例的覆盖值 2，#684 对应 `imm_splice` 中 `bit_rep` 实例的覆盖值 27。

本构建的发射跳转 `0x14023efda` 为 `constant` 生成与记录宽度相同的掩码，并从配置序列的第 0 项取值。`0x14023247a` 的 `static_value` 路径读取配置序列末项，随后以 U64 发布 pin 0。归档两种数值模板的 `+0xa8` 都是 1。复核记录、存档绑定、原版正文和整页 O2 对照时运行共用族判据。

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
PYTHONPATH="$tc_main/tmp/pydeps" python -B -X utf8 native/si/check_run_families.py \
    --run "$tc_main/tmp/si-feedback/rv32im-v6-02" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --registry check_constant_families --selection 1,2,46,90 --expected-count 67 \
    --require-complete --work tmp/shared-run/constant-families
PYTHONPATH="$tc_main/tmp/pydeps" python -B -X utf8 native/si/test_constant_family_mutations.py \
    --run "$tc_main/tmp/si-feedback/rv32im-v6-02" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --driver tmp/shared-run/constant-families/run_family_test.exe \
    --work tmp/shared-run/constant-mutations
```

`records.tsv` 列出 67 条记录的图发射状态、拒因和原正文对照，当前归档 67 条均发射成功。候选和原版各执行 20 次并逐字节比较整页。交换 #230 和 #231 的配置后，只有这两条的值变化。改动 #248 的父实例配置值但保持形状针宽度时，构图拒绝。`run_constant_families_test.cc` 另验 1、4、7、32、63 和 64 位截断以及 `INT64_MIN` 和错永久 ID。

## RV32IM 打包、拼接和拆分

同一请求的 52 条 maker、splitter 和 concatenator 走 [共用端口和 O2 夹具](check_run_families.py)。固定宽度 maker 按 pin 号从低位起装入等宽槽，窄输入补零，断开的槽装零。变宽 concatenator 累加实际输入位宽，断开的输入占 0 位。splitter 从低位起按等宽槽切分。模板按本构建已核形态校验端口数和位宽。

其中 51 条通过构图，79 个输出各核对 84 组数值及整页。独立原版夹具执行全部 52 条记录的 80 个输出，每条列可区分顺序或槽内容错误的数值。四条 kind 110 的第四针在端口分配为 U2，原版 run 和 refresh 均发布 U1。仅在已核无读者边界时将 U1 并入 U2 端口，外部读者反例拒绝。`#45` 的输入来自键盘 `#43` 的条件写入，仍拒绝。`records.tsv` 列全部记录的数值和拒因。[运行命令](README.md#rv32im-打包族复跑)

## RV32IM 特殊效果

`87`、`91`、`92`、`93` 的 8 条记录已完成同构建原序发射。按真实存档绑定停机文字、两个画面 bank 和坐标键盘配置。完整归档的双方在自然执行和带探针的停机轨迹中一致。模式边界和原生表现层巡检证据见 [RV32IM 设备效果](../../docs/notes/2026-12-01-rv32im-device-effects.md)。

## 未覆盖

跳表清单中尚未覆盖的 kind 范围为 `5–6`，`11`，`14–15`，`21–22`，`24`，`35–36`，`38`，`40–41`，`43`，`48–50`，`52–53`，`57–59`，`62–68`，`70–77`，`79`，`81–83`，`86`，`88–89`，`95–96`，`100`，`102–104`。[dispatch.tsv](../../docs/notes/2026-12-01-si-generation/dispatch.tsv)

在 `71db376` 的历史盘点中，跳表与两份归档共见到 114 个 kind，其中 32 个有至少一种已验形态。单看 RV32IM request 2 有 61 个 kind、692 条记录，139 条符合已验局部形态，其中 112 条通过盘点的局部筛查。父件输出别名涉及 33 个网，与模板分类有重叠。[记录级盘点](../../tmp/shared-run/rv32-batch-ppuyPh/coverage/result.md)

已列 kind 的其他模板形态仍待验证，包括归档中未出现的开关位宽、任意早晚拓扑、多个状态对和动态高阻输出。另一个构建需重新绑定 kind 及模板证据。[总线取证边界](../../docs/notes/2026-12-01-si-generation/evidence.md#f-例子与实验边界)
