# `mode_run` 共用计划内核

`run_plan.hh` 是发射与规划共用的 C++20 接口。适配器按请求拥有 `PreparedRequest`，将同请求的记录、端口、状态槽和动作交给模板。`observed_region` 表示动作顺序来自核定区域，`captured_index_array` 表示来自采集的索引数组。模板产出的 `SemanticGraph` 记录每次值定义和每项效果的来源动作，以及原序。`original_plan` 生成原序计划，调用方可提交另一个引用该图的 `ExecutionPlan`。两者都交给 `emit_run`，接口校验图和计划后返回整段 `.si`，拒绝时抛出 `RunPlanError`。

内核支持 `U1`、`U8`、显式转换、取位、定宽取反、无符号比较、八位打包、纯位运算、模加、输入、选择和状态读取。效果包括回放写、缓存写、状态写、输出和带守卫的 `Halt`。`Halt` 调用当前 `mode_run` 的 `halt()`，同拍后续步骤仍执行。关卡绑定使用 `level_input`、`input_replay` 和 `level_output`。内核自测外壳提供 `#RUN_INPUT`、`#RUN_OUTPUT`、`#SIMULATION_STATE` 三个基址，以及相关字节位置的有效且互不重叠的绑定。外壳输入输出编号是相应基址的字节偏移，状态槽偏移由 `StateSlot` 提供。保留代码可通过 `runv<ValueId.index>` 读取声明已知的外部消费值，外围须为该前缀留出命名空间。适配器负责核定请求身份、区域和外部读者证据。外部读者缺证时保留 `boundary.complete = false`。

状态槽从版本 0 开始。缓存写与状态写均产生后继版本。受守卫的写产生统一的后续版本，未触发时内容仍是前一版本。效果守卫本身是读者，效果参数和守卫都需在该效果前定义。原序中的选择先读 U1 条件，再取对应臂的值。

验证器接受原序，或一个受限的分支和汇合。分支用原选择器的条件，只把一个可证明纯且总能求值的生产者移进其原选择臂。该值在图上只有这个读者，边界证据也须确认无外部读者。其余定义及效果保持原序，汇合使用每条入边原来选择的来源并绑定原选择器的 `ValueId`。因此新增分支的两个来源都各自可读。SI 声明要求初值，汇合临时量在每条入边赋值后才可被读取。验证器拒绝其余改写。增加新形状时须扩展相应验证和发射逻辑。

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

## 共用模板入口

`build_run_graph` 接收 `PreparedRequest` 和同请求的 `RunTemplateBindings`，返回已通过 `validate_graph` 的 `SemanticGraph`。入口按已核构建和 kind 分派。绑定提供关卡字段及回放槽、关卡输出记录、成对的状态与缓存槽，以及输出端口的外部读者证据。缺省边界证据为未知。多驱动网的读者证据绑定到末驱动的输出端口。首批仅支持 U1 开关共享网、一个可选的 U8 延迟对和固定低 `output_is_z` 的关卡字输出。[逐 kind 覆盖清单](run_templates_coverage.md)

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
