# `mode_run` 共用计划内核

`run_plan.hh` 是发射与规划共用的 C++20 接口。适配器按请求拥有 `PreparedRequest`，将同请求的记录、端口、状态槽和动作交给模板。`observed_region` 表示动作顺序来自核定区域，`captured_index_array` 表示来自采集的索引数组。模板产出的 `SemanticGraph` 记录每次值定义和每项效果的来源动作，以及原序。`original_plan` 生成原序计划，调用方可提交另一个引用该图的 `ExecutionPlan`。两者都交给 `emit_run`，接口校验图和计划后返回整段 `.si`，拒绝时抛出 `RunPlanError`。

首批支持 `U1`、`U8`、显式转换、纯位运算和模加、编号输入、选择、状态读取、缓存写、状态写和输出。外围提供 `#RUN_INPUT`、`#RUN_OUTPUT`、`#SIMULATION_STATE` 三个基址，以及相关字节位置的有效且互不重叠的绑定。输入输出编号是相应基址的字节偏移，状态槽偏移由 `StateSlot` 提供。保留代码可通过 `runv<ValueId.index>` 读取声明已知的外部消费值，外围须为该前缀留出命名空间。适配器负责核定请求身份、区域和外部读者证据。外部读者缺证时保留 `boundary.complete = false`。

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
