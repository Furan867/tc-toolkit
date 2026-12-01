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
| 12 | `switch_bit`、`emit_switch` | U1 多驱动网，按动作顺序累积 OR/AND。`BUS` 审计核对末驱动和冲突、有效性定义的顺序。 |
| 16 | `maker_bit_8` | 八路 U1 打包为 U8。`PACK` 审计核对归档生产者，发射检查核对按需臂。另有常量字节图的连线判据。 |
| 17 | `splitter_bit_8` | 旧态 U8 拆八位参与 Counter 增量，检查输出、缓存和提交的逐拍轨迹。 |
| 42 | `mux` | U1 条件选择两个 U8。`Set=0/1` 两种路径都进入逐拍比较。 |
| 55 | `delay_line_word` | 同一永久 ID 的正负记录成对。`DELAY` 审计和逐拍轨迹核对旧态读取、U8 缓存和晚提交。 |
| 60 | `level_input_1_pin` | 关卡 `Set` 和回放绑定。`REPLAY` 审计和逐拍比较。 |
| 61 | `level_input_word` | 关卡 `Value` 和回放绑定。`REPLAY` 审计和逐拍比较。 |
| 69 | `level_output_word` | U8 `output` 和固定低 `output_is_z`。`OUTPUT` 审计和逐拍比较。 |

常量字节图和改板名后的归档包分别验证直接入口及离线桥。边界缺证和额外读者限制按需移动。状态版本、请求身份、缺失网读者和传输版本均有拒绝用例。Kind `51` 与 kind `0` 共用跳转地址，直接入口测试要求拒绝 kind `51`。 [直接入口测试](run_templates_test.cc) · [离线桥负例](counter_run_bridge.cc)

第 2 批核对 `tmp/si-feedback/rv32im-v6-02/request` 的 RV32IM request 2，源码 SHA-256 为 `959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950`。复核时执行 `python -B tools/circuit_graph.py report <request> --board rv32im --out <new-dir>`，按 kind 在 `graph.json` 中定位全部 36 条记录，对读 `ports`、`nets` 及 `source_lines.components` 所指的 `request.si` run 原语句。下表的网号按端口顺序排列。所有输入、输出都是 U1，记录的输出 pin 都为 0，输入 pin 从 0 连续编号。原语句的输入 `U1` 转换在已定宽输入上是恒等转换，结果按 U1 发射。[真值表和拒绝判据](run_templates_test.cc)

| kind | 模板 | 记录数 | 代表记录与 run 行 | 输入网 → 输出网 | 结果 |
| ---: | --- | ---: | --- | --- | --- |
| 1 | `off` | 4 | 630，6594 | 无 → 410 | `U1 0` |
| 4 | `and_bit` | 19 | 373，7075 | 760、764 → 766 | U1 AND |
| 7 | `or_bit` | 5 | 363，8232 | 1513、1509 → 1517 | U1 OR |
| 8 | `or_3_bit` | 1 | 384，7140 | 790、788、784 → 792 | 三输入 U1 OR |
| 9 | `nor_bit` | 7 | 571，7120 | 768、782 → 784 | U1 OR 后按 U1 取反 |

这 36 条记录的端口原值 `state` 均为 0，每个输入网都找到驱动，每个输出网都找到读者。缺端口、无驱动或无读者、无效位宽、非 U1 与未核共享驱动由入口拒绝。OR 记录 198 的输入网 2860 有七个开关驱动，沿用已结算网的读取规则。M2 在记录 198 的输出网 2875 同时列出父记录 16 的端口，原 run 行 10285 由记录 198 定义该网。父件别名适配和实际非开关共享驱动仍待单独验证。

## 未覆盖

其余 88 个 kind 的覆盖证据为 dispatch 清单，入口拒绝这些 kind。`5–6`，`11`，`13–15`，`18–41`，`43–54`，`56–59`，`62–68`，`70–104`。[dispatch.tsv](../../docs/notes/2026-12-01-si-generation/dispatch.tsv)

已列 kind 的其他模板形态仍待验证，包括单驱动开关、其他宽度、任意早晚拓扑、多个状态对、动态高阻输出，以及运行中实际触发总线冲突停机的轨迹。Counter 的 `BUS` 审计覆盖生成顺序与比较关系。另一个构建需重新绑定 kind 及模板证据。[总线取证边界](../../docs/notes/2026-12-01-si-generation/evidence.md#f-例子与实验边界)
