# `mode_run` 共用计划内核

`run_plan.hh` 是发射与规划共用的 C++20 接口。适配器按请求拥有 `PreparedRequest`，将同请求的记录、端口、状态槽和动作交给模板。`observed_region` 表示动作顺序来自核定区域，`captured_index_array` 表示来自采集的索引数组。模板产出的 `SemanticGraph` 记录每次值定义和每项效果的来源动作，以及原序。`original_plan` 生成原序计划，调用方可提交另一个引用该图的 `ExecutionPlan`。两者都交给 `emit_run`，接口校验图和计划后返回整段 `.si`，拒绝时抛出 `RunPlanError`。

内核支持 `U1`、`U8`、`U32`、显式转换、取位、定宽取反、无符号比较、八位打包、纯位运算、模加、U32 模取负、U32 无符号除法和余数、输入、选择和状态读取。效果包括回放写、缓存写、状态写、输出和带守卫的 `Halt`，也包括时钟推进、坐标键盘消费与屏幕写。设备结果引用已经执行的效果。`Halt` 可在 `halt()` 前发出 `set_error`，同拍后续步骤仍执行。关卡绑定使用 `level_input`、`input_replay` 和 `level_output`。内核自测外壳提供 `#RUN_INPUT`、`#RUN_OUTPUT`、`#SIMULATION_STATE` 三个基址，以及相关字节位置的有效且互不重叠的绑定。外壳输入输出编号是相应基址的字节偏移，状态槽偏移由 `StateSlot` 提供。U32 每次访存占四字节，校验器拒绝重叠状态槽、同基址的部分重叠 IO 和超出偏移范围的访问。保留代码可通过 `runv<ValueId.index>` 读取声明已知的外部消费值，外围须为该前缀留出命名空间。适配器负责核定请求身份、区域和外部读者证据。外部读者缺证时保留 `boundary.complete = false`。

状态槽从版本 0 开始。缓存写与状态写均产生后继版本。受守卫的写产生统一的后续版本，未触发时内容仍是前一版本。效果守卫本身是读者，效果参数和守卫都需在该效果前定义。原序中的选择先读 U1 条件，再取对应臂的值。

验证器接受原序或一个受限的分支。单读者计划用原选择器的条件，把生产者移进原选择臂，并汇合至原选择器的 `ValueId`。双读者计划要求原序中两个相邻的 `Select`，各在一臂读取同一个生产者，条件和另一臂都在第一个选择器前定义。`SharedDemandGuard` 按生产者所在选择臂的极性取两个条件的并集。真分支先求一次生产者，再按原 `Select` 写入两个汇合结果。假分支各取原选择的另一臂。

两种分支都要求生产者属于支持的纯运算，且边界证据确认无外部读者。验证器从图的操作数和效果重建读者，核对求值域、汇合来源及原序。其余定义和效果保持原序。SI 声明要求初值，每个汇合结果在两条入边上都被赋值。

## 固定离线复跑

从仓库根运行以下命令。核心和负例只需要 C++20 编译器。

```sh
mkdir -p tmp/shared-run/kernel/core
g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror -O2 \
    native/si/run_plan.cc native/si/run_plan_test.cc \
    -o tmp/shared-run/kernel/core/run_plan_test.exe
tmp/shared-run/kernel/core/run_plan_test.exe tmp/shared-run/kernel/core
```

Win64 轨迹验证另外需要 Bash、MinGW GCC 和既有 simplexc 构建依赖。

```sh
python simplexc/tools/build.py simplexc_cli
bash native/si/check_run_plan.sh simplexc/build/simplexc_cli.exe tmp/shared-run/kernel/check
```

所有正例共享一个人工图。验收程序把两份原样区域接入同一外壳，用 simplexc/O2 生成 COFF，链接后在测试进程私有页执行，每组输入重置初值。另编译带测试探针的两份区域。探针记录缓存写、增量求值及其结果、状态提交和输出的顺序。探针报告的是发射计划的动态求值次数。该小夹具的无探针 O2 机器码会将两臂合并为同样的无条件增量和条件移动。

| `Set, Value, old` | 期望 `cache, committed, output` | 原序增量次数 | 按需增量次数 |
| --- | --- | ---: | ---: |
| `0, 9, 255` | `255, 0, 255` | 1 | 1 |
| `1, 3, 127` | `127, 3, 127` | 1 | 0 |

负例直接走 `emit_run`，分别核对错请求、额外无条件或守卫读者、外部读者未知或存在、陈旧状态版本、写后移动旧态读取、错误或不可用的汇合来源，以及效果遗漏、重复和错序。漏写用例先用仍写入原值的有效图发射，再删除对应效果并要求拒绝。

## 自动按需规划复跑

```sh
bash native/si/check_demand_plan.sh simplexc/build/simplexc_cli.exe tmp/shared-run/demand/check
```

检查器复用单读者夹具的 `U8` 增量、缓存和提交，并用 S1 的四格输入覆盖双读者。在四种选择臂极性下，两组输出都走无探针 O2 对照，另用带探针 O2 检查效果顺序和增量次数。违反相邻、独立、闭合读者边界或纯运算限制的夹具回退原序。手改守卫、汇合、效果顺序或生产者位置的计划由 `validate_plan` 和 `emit_run` 拒绝。

U32 离线复跑验证已核模板的级联形态和独立双选择器夹具。`word-cascade` 以定宽取负生成除数，原序执行 MOD→NEG→MUX 与 DIV→NEG→MUX，验证零、最高位、全一和另外两组输入的两种选择。双选择器夹具执行原序、按需及附加无条件读者三臂，用 GDB 计数无探针 O2 产物的 `div` 指令。所有夹具均核对整页字节。需 Win64、Bash、MinGW GCC、GNU objdump 和 GDB。

```sh
bash native/si/check_u32_divmod.sh simplexc/build/simplexc_cli.exe tmp/shared-run/u32-div/check
```

## 共用模板入口

`build_run_graph` 接收 `PreparedRequest` 和同请求的 `RunTemplateBindings`，返回已通过 `validate_graph` 的 `SemanticGraph`。入口按已核构建和 kind 分派。绑定提供关卡字段及回放槽、关卡输出记录、成对的状态与缓存槽，以及输出端口的外部读者证据。缺省边界证据为未知。多驱动网的读者证据绑定到末驱动的输出端口。[逐 kind 覆盖清单](run_templates_coverage.md)

直接入口测试构造不同的板名、记录编号和端口拓扑，验证已知与未知的边界，拒绝错请求、未知构建、未支持 kind、无对应输出的边界及提前读取。复跑命令从仓库根执行。

```sh
work=tmp/shared-run/templates
mkdir -p "$work"
g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror -O2 \
    native/si/run_plan.cc native/si/run_templates.cc native/si/run_templates_test.cc \
    -o "$work/run_templates_test.exe"
"$work/run_templates_test.exe"
```

## Counter request 4 归档复跑

`check_counter_run_bridge.py` 复用 Counter 检查器的请求核验与 M2 解析，验证源和拓扑快照摘要，导出 `prepared_run 1` 文本。原始索引数组未采到。适配器逐项核对发射快照里的记录身份，按 `observed_region` 导出 53 条动作，包括有空块证据的记录 0。C++ 离线桥通过 `build_run_graph` 构图并核对归档动作顺序，再将同一张图交给 `original_plan` 和 `plan_single_demand`。归档检查器核定记录 19 的网 374 无外围读者，为该输出提供边界证据，并独立检查发射结果是否将该打包值移入 `Set=0` 臂。

检查器将两个 `emit_run` 结果分别拼入同样的归档外围，逐字节核对外围和 `refresh`，各自与归档原版作 simplexc/O2 比较。每个候选都跑原样最终提交和带探针 383 拍，逐拍核对 Set、Value、两个回放槽、输出、有效位和两个状态字节。另验错请求计划、外部读者缺证、额外无条件读者、陈旧状态版本、M2 缺读者与错传输版本。变更板名后两臂的区域必须分别逐字节相同。O2 路径核对用日志指向的 `candidate.bin`，探针版产物用于逐拍校验。

```sh
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
work=tmp/shared-run/counter-auto-planning
mkdir -p "$work"
TC_LLVM_DIR="$main/simplexc/.deps/llvm" cmake -S simplexc -B simplexc/build/cmake -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-mingw-w64devkit.cmake
cmake --build simplexc/build/cmake --target simplexc_cli objs -j 8
g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror -O2 \
    native/si/run_plan.cc native/si/run_templates.cc native/si/demand_plan.cc \
    native/si/counter_run_bridge.cc \
    -o "$work/counter_run_bridge.exe"
PYTHONPATH="$main/tmp/pydeps" PYTHONUTF8=1 python -B native/si/check_counter_run_bridge.py \
    --archive "$main/tmp/si-feedback/counter-v6-02b/request" \
    --bridge "$work/counter_run_bridge.exe" --work "$work/check"
```

关卡对照使用现有 Win64 离线宿主及检查器要求的原厂 DLL 只读副本。`--work` 必须是新目录。

## 整请求事务复跑

`run_transaction.hh` 提供 `transact_run_request`。适配器核定整段边界并传入同请求的外围字节、准备记录和绑定。接口先独立发射整段，再将完整候选交给编译回调。调用方可发布返回值中的完整源码和已校验产物。覆盖拒绝或可恢复的候选编译失败调用一次整请求回调。原请求回调失败时不返回发布值。

```sh
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
work=tmp/shared-run/transaction
mkdir -p "$work"
g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror -O2 \
    native/si/run_plan.cc native/si/run_templates.cc native/si/run_transaction.cc \
    native/si/run_transaction_test.cc -o "$work/run_transaction_test.exe"
PYTHONPATH="$main/tmp/pydeps" python -X utf8 -B native/si/check_run_transaction.py \
    --toolkit "$main" --work "$work/acceptance" --bridge "$work/run_transaction_test.exe"
```

`--toolkit` 提供固定的两份归档、原厂 DLL 只读副本和 simplexc 构建依赖。`--work` 必须是新目录。每次调用的回退、源码、产物和入口都可从该目录复核。[生产缺口及判据](../../docs/notes/2026-12-01-run-request-transaction.md)

## RV32IM request 2 状态对离线复跑

`RunTemplateBindings.enable_extended_state_pairs` 默认关闭，开启后可绑定 `delay_line_bit`（U1）和受使能 `register_word`（U32）。`delay_line_word`（U8/U32）沿用原入口。状态对使用 `StateRead`、`CacheWrite` 和 `StateWrite`。输出网发布早段读取的版本，寄存器的晚动作从 in0 读取使能、从 in1 读取写入值。`PortBindings.net` 返回同请求的早态发布、缓存写入、refresh 读缓存和网读者证据。

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
python -X utf8 -B native/si/check_state_pairs.py \
    --archive "$tc_main/tmp/si-feedback/rv32im-v6-02/request" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --work tmp/shared-run/states/check
```

`pairs.tsv` 枚举四对。候选由原始记录、端口、状态偏移和已核顺序构图，独立参考执行对应的归档 run 和 refresh 正文。两臂使用相同的参数化外围输入，并保留 #214、#217、#219 的图内连接。整页对照核验关闭使能、refresh 回放、`#217` 在晚动作之后读取早态，以及停机拍在 `Halt` 后继续提交。`COST` 报告夹具的 O2 `.text` 和反汇编指令条数。[状态对覆盖](run_templates_coverage.md#rv32im-状态对)

## RV32IM request 2 两族离线复跑

`check_run_families.py` 从固定请求选择 `legacy50`、`101`、`80` 或 `both`。配置从计划摘要绑定的暂存电路中恢复，端口和段外读者取自 `PortBindings`。观察顺序记为 `observed_region`。两族复用 `prepared_run` 请求头和 `run_family_test.cc`，通过 `build_run_graph`、`original_plan` 和 `emit_run` 发射。原版正文逐记录独立核对。发射成功的投影与原版各用固定 simplexc/O2 执行，按独立数值期望核对整页。

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
TC_TOOLKIT_ROOT="$tc_main" python -X utf8 -B -m unittest tools.test_si_port_bindings
for selection in legacy50 101 80 both; do
    PYTHONPATH="$tc_main/tmp/pydeps" python -X utf8 -B native/si/check_run_families.py \
        --run "$tc_main/tmp/si-feedback/rv32im-v6-02" \
        --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
        --selection "$selection" --require-complete --work "tmp/shared-run/families/$selection" || exit
done
```

每次使用新工作目录。`records.tsv` 记录逐记录发射结果和原版正文对照。组合选择要求发射并核对全部 221 条，两臂都比对独立数值期望和整页字节。另为 #417 提供非零输入，以区分移位方向。含 #208 的选择也执行独立的网 2880 夹具，两臂保留归档的两次守卫贡献与父件冲突收尾，并按数值、有效性与停机时读到的缓冲值核对整页。

`services/si_saved_indexers.py` 提供归档电路的配置解析。以上命令只需归档计划、暂存电路以及请求目录。旧 `check_slice101.py` 的原始存档字节交换和历史向量复跑仍使用原取证脚本和夹具。

## RV32IM request 2 纯逻辑、比较与 MUX

下列命令在同一张图中组合 16 个 kind，选取归档中的全部 148 条。固定 simplexc/O2 分别执行候选、原版和两种错误候选，并对照独立数值模型检查整页。逐记录发射结果和拒因见输出目录的 `records.tsv`。

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
PYTHONPATH="$tc_main/tmp/pydeps" python -X utf8 -B native/si/check_run_families.py \
    --run "$tc_main/tmp/si-feedback/rv32im-v6-02" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --registry pure_run_family --selection 1,2,3,4,7,8,9,10,18,19,20,23,26,27,28,42 \
    --expected-count 148 --require-complete --work tmp/shared-run/wave2/pure
```

148 条原版正文及共用图均通过。覆盖全部 27 条 EQ、六条 U7 AND、34 条 MUX，以及 #214、#217 的延迟旧态读者和 #219 的后继消费。EQ #61、#237、#410 的物理端口宽度为 U2，归档中 run 和 refresh 均写 U1，且无读者。图以 U1 计算并转换为未读端口的 U2 宽度，存在读者或边界缺证时拒绝。

其他纯组合族在自己的 Python 模块导出 `FAMILIES = {kind: FamilySpec(...)}`。`FamilySpec.label` 核对原版动作名，`check_reference(record, body)` 独立核对存档正文，`evaluate(record, inputs)` 接受运行时输入 pin 到整数的映射，返回已发布输出 pin 到整数的映射。`FamilyRecord.inputs` 与 `.outputs` 保留原始端口。`configuration_inputs(record)` 选择原始配置输入针，由端口服务核对同请求的形状连线。`observed_outputs(record)` 选择有证发布的原始输出针，共用驱动与图中实际发布逐 pin 比对。需要原生记录字段时用 `prepare_record(raw, record)`，需要存档常量时用 `prepare(archive, run_dir, records)` 返回记录下标到 `SavedConstant` 的映射。

将注册模块所在目录加入 `PYTHONPATH`。使用同一入口的 `--registry MODULE --selection KIND[,KIND...] --expected-count N`，已知拒因可用 `--expect-rejection RECORD=REASON` 固定。每个已观测输出要求同请求的发布与读者证据。段外 run 读者以及 refresh 读者保留在边界中。C++ 驱动拒绝有副作用的图。两路 O2 执行分别核对数值和整页字节。

`run_family_test PREPARED --origins PATH` 另按已验证的原序写出无标题的 `valueId recordIndex` 文件，包含外部读取和中间定义。标准输出仍是逐 pin 的 `RESULT` 与发射区域。

## RV32IM request 2 加乘与译码

[端口证据和复跑命令](../../docs/notes/2026-12-01-si-arithmetic-decoders.md#复跑)

## RV32IM 打包族复跑

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
python -X utf8 -B native/si/check_packing_families.py \
    --run "$tc_main/tmp/si-feedback/rv32im-v6-02" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --work tmp/shared-run/wave2/packing-check
```

使用新工作目录。`records.tsv` 给出每条记录的构图结果、拒因、实际执行的原版 O2 向量和错误规则的结果。`--require-complete` 将记录级拒绝变成非零退出。

## 开关与合流的归档复跑

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
python -X utf8 -B native/si/check_guarded_drives.py \
    --counter "$tc_main/tmp/si-feedback/counter-v6-02b/request" \
    --rv32im "$tc_main/tmp/si-feedback/rv32im-v6-02/request" \
    --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
    --work tmp/shared-run/switch-family/check
```

两份归档的动作顺序标记为 `observed_region`，因为只保存了原生下标数组的长度。候选使用同请求端口描述、记录及类型化绑定。原版 run 正文进入独立对照。夹具提供投影外的上游值，以及 2154 两个 RAM 端口已求得的 U32 数据。`check_run_bus.sh` 用两次冲突验证 `halt` 结束后续拍，该拍仍完成输出和提交。[覆盖清单](run_templates_coverage.md#归档开关与合流)

## RV32IM request 2 RAM 离线复跑

先跑 2154 的五路驱动和真实 store #5，再跑归档中全部 RAM、load 和 store。候选正文来自原始请求记录、端口和观察到的动作顺序。参考正文取自独立的归档 SI，两臂都执行保留的 refresh 以读取候选或原版写入的缓存。每组用固定 simplexc/O2，逐拍核对地址截断、缓存、RAM 数据和边界写、run 总线与冲突、refresh 回放及整页字节。[覆盖表](run_templates_coverage.md)

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
for selection in core family; do
    python -B -X utf8 native/si/check_ram_family.py \
        --request "$tc_main/tmp/si-feedback/rv32im-v6-02/request" \
        --cli "$tc_main/simplexc/build/simplexc_cli.exe" \
        --selection "$selection" --work "tmp/shared-run/ram-family-review/$selection" || exit
done
```

`--work` 使用新目录。两组各 16 拍，包括禁写、冲突拍继续提交、全禁用总线和非对齐边界。夹具额外映射倒序 store 的回绕地址以核对原始 `U32` 减法结果。缺绑请求、RAM ID、缓存、总线顺序和未证选项端口均拒绝。更改计划丢失回放或提交也会拒绝。

## RV32IM 配置针与探针复跑

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
run="$tc_main/tmp/si-feedback/rv32im-v6-02"
cli="$tc_main/simplexc/build/simplexc_cli.exe"
python -X utf8 -B native/si/check_run_families.py --registry check_configured_families \
    --selection 94,117 --expected-count 16 --require-complete \
    --run "$run" --cli "$cli" --work tmp/shared-run/rest/registry
python -X utf8 -B native/si/check_configured_families.py \
    --run "$run" --cli "$cli" --work tmp/shared-run/rest/configured
python -X utf8 -B native/si/check_shared_actions.py \
    --archive "$run/request" --cli "$cli" --work tmp/shared-run/rest/shared
```

独立插件补测了偏移互换、错配置针、错发布针、错阶段及整请求的网 990 边界。共用空动作检查器从同请求分类 probe，并与原版 run、refresh 的空块核对。

## RV32IM 设备效果离线复跑

`check_device_effects.py` 从归档记录、存档和端口构建四类设备的 run 图。完整 SI 替换八个设备动作与键盘的三端口打包读者。原档与候选通过固定 simplexc/O2 在离线宿主中执行，逐拍核对停机、设备开关、后置状态提交和可选回调。复跑命令、原生分派和 refresh 边界见 [RV32IM 设备效果](../../docs/notes/2026-12-01-rv32im-device-effects.md)。
