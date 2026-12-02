# 四条共享总线的离线放行判据

## 判据

- 用可信同请求收据绑定图和 SI 的两个摘要。从 SI 的类型化 HIR 重建写点和读点。图上的物理贡献者必须与实际 run 写点一一对应，使能和数据的针号连接同一写点。单独对账父件镜像、空 run probe、全部直接读者及结算归属。
- 对每条驱动，在实际求值点追踪使能的到达定义。可选取一个在本拍求值一次且支配所有相关读点的定宽局部量作为任意符号值。符号量必须无后续写入、无引用逃逸。中间可写局部量按语句位置区分版本，支持有界纯表达式和受守卫的局部汇合。任一未知值、无法绑定的读取、求解器超时或两两重叠都拒绝。
- 所有普通读者须在末贡献之后。父件结算前允许有已绑定的值读者，保留它们的原位置。AND 和有效位只能有核定结算中的内部用途。两路累积器分别以零、全一开始。至多一路有效时，零驱动仍为零，单驱动时 OR 与 AND 都等于该数据，`OR > AND` 恒假。
- 候选的唯一改动是原位置的 `|=` 变为 `=`，删 AND 种子及更新和已证无用的结算。逐字节限制这一编辑集合，使缓存写、回放、`mode_refresh`、非目标冲突处理、当拍输出及后续提交保持原序。`native/si/run_templates.cc` 的 RAM 读口即使关闭驱动仍写缓存，`halt()` 结束后续拍，当拍仍执行余下效果。复跑见下文。

## 归档裁决

配对取 `capture.decoder-graph/graph_02.tsv` 与 `source_02.si`，使用 `tmp/hwir-noncpu/replica-fold/decoder-graph.pair.json`。`feat/tc-demand-regions@d812dd6` 的 `docs/status.md` 记录了四网加位复制的旧实测范围。旧 `bus-smt-summary.tsv` 的四个 `unsat` 只用于提名。这里的判定重新读取归档 SI 的 HIR。

| 网 | 同请求样本 | 真实驱动记录，按 run 顺序 | run 值读者与结算 | 裁决 |
|---|---|---|---|---|
| 1383 | `vid1170`，7692 行 | 454、453、428、452、427、426 | 362、285、158 读已结算值，426 结算。另核父件 16、77、81、87 和 probe 17 | 通过 |
| 1726 | `value_2`，7671 行 | 365、318、190 | 15 读末贡献且未结算的值，16 结算。77、81 的输出也是父件镜像 | 通过 |
| 2730 | `value_2`，7671 行 | 347、157、307、328、343 | 10 在 16 结算前提交末贡献值。77、81 的输出也是父件镜像 | 通过 |
| 2860 | `vid1687`，8607 行 | 196、177、172、183、182、181、179 | 198、168 读已结算值，179 结算 | 通过 |

两条较难的网共享 `value_2` 这一处 U32 读。`vid1153` 在 7672 行初始化，7674–7677 行按 `vid1112` 贡献 `value_2`，7684 行无条件写刷新缓存。8099、8299 和 8602 行读取同一到达版本。直接把可写的 `vid1153` 当作冻结样本时，1726、2730 都被拒绝。在 8299 行前插入 `vid1153 = U32 3` 后，两个网的原守卫在 `value_2=0x17` 时均有重叠。1383 的重复译码配置在 `0x23` 出现重叠。2860 的译码器取消禁用条件后在 `0x6f` 出现重叠。四个变异都重新求解得到 SAT。原版四条均得到 UNSAT，新板或跨请求字节须重做该证明。2880 超出本次四网范围。

## 复跑

从独占工作树根运行。需要 C++23、Python 3.10+ 和 Z3。主树路径只读，`--work` 是新的输出子目录。

```sh
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
work=tmp/shared-run/high-concurrency/bus-proof
capture="$main/tmp/route-validation/live/fixture/capture.decoder-graph"
z3=D:/bin/oss-cad-suite/bin/z3.exe
mkdir -p "$work"
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Werror -c \
    native/si/bus_guard_proof.cc -o "$work/bus_guard_proof.o"
g++ -std=c++23 -O2 -Wall -Werror "$work/bus_guard_proof.o" \
    simplexc/codegen/module_build.cc simplexc/frontend/{decls,lexer,parser,frontend}.cc \
    simplexc/sema/{analyze,layout,types}.cc -o "$work/bus_guard_proof.exe"
PYTHONUTF8=1 python -B native/si/check_bus_guard_proof.py \
    --proof "$work/bus_guard_proof.exe" --z3 "$z3" \
    --graph "$capture/graph_02.tsv" --source "$capture/source_02.si" \
    --receipt "$main/tmp/hwir-noncpu/replica-fold/decoder-graph.pair.json" \
    --work "$work/archive-replay" \
    --net 1383 vid1170 --net 1726 value_2 --net 2730 value_2 --net 2860 vid1687
PYTHONUTF8=1 python -B native/si/test_bus_guard_proof.py \
    --proof "$work/bus_guard_proof.exe" --z3 "$z3" --toolkit "$main" -v
bash native/si/check_run_bus.sh "$main/simplexc/build/simplexc_cli.exe" "$work/u1-replay"
python -B -X utf8 native/si/check_ram_family.py \
    --request "$main/tmp/si-feedback/rv32im-v6-02/request" \
    --cli "$main/simplexc/build/simplexc_cli.exe" --selection core --work "$work/ram-replay"
```

主树 `tmp/shared-run/high-concurrency/bus-proof` 的 `archive.log` 给出四条裁决，`archive/` 保存源行绑定、SMT 查询和求解输出。`tests.log` 包括同网号错读值版本、漏驱动、漏读者、较早读者、活跃高阻、禁用时遗漏缓存写、冲突拍提前返回和错请求收据。`native-u1.log` 的两组冲突都在首拍停止并完成该拍输出和回放。`native-ram.log` 验证两臂各 16 拍的 RAM、缓存、总线和状态提交。
