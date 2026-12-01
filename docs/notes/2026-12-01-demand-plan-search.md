# 区域执行计划有界搜索与 O2 站点核对

`search_demand_plan` 在既有一读者分支和双读者共享守卫中搜索。调用者可传入估价函数，或通过函数查询同一工作负载、同一编译配置的离线成本表。[执行计划设计 §4](2026-11-29-tc-execution-plan-design.md#4-优化阶段与计划求解)

搜索比较每拍成本。候选上界严格低于原序下界且为唯一最低上界时采用候选。原序或候选缺少有限、非负且有序的区间时，该区间不参与取舍。边界未闭合等情况沿用既有提名过滤。原序始终先计价，提交验证器的一次提名占一个预算槽，合法方案才交给成本函数。`plan_single_demand` 仍采用原序首个合法提名。

## 四组等权样本

所有站点为无探针 `tc_main` 的相对指令地址。指令数计入入口到尾跳转（含）执行的全部指令，样本顺序为两个读者的需求 `00/01/10/11`。按需 SI 对两个夹具的生产者执行数都是 `0/1/1/1`，原序 SI 都是 `1/1/1/1`。期望由夹具输入与两个读者的需求并集独立推得。[U32 宿主](../../native/si/run_u32_divmod_host.cc) · [U8 宿主](../../native/si/run_plan_trace.cc)

| 现有夹具 | 方案 | GDB 总指令数 | GDB 生产者指令命中 | 独立期望来源（`tc_main` 反汇编） |
|---|---|---|---|---|
| U32 `quotient` | 原序 | 21/21/21/21 | `div` 1/1/1/1 | 直线 21 条，`div +0x20` |
| U32 `quotient` | 按需 | 15/28/28/28 | `div` 0/1/1/1 | `je +0x22` 按 `p OR q` 分流。共用 9 条前缀和 4 条尾部，两臂各 2 或 15 条，`div +0x35` 在需求臂 |
| U32 `remainder` | 原序 | 22/22/22/22 | `div` 1/1/1/1 | 直线 22 条，`div +0x24` |
| U32 `remainder` | 按需 | 17/31/31/31 | `div` 0/1/1/1 | `je +0x24` 按 `p OR q` 分流。共用 10 条前缀和 5 条尾部，两臂各 2 或 16 条，`div +0x38` 在需求臂 |
| U8 `shared-tt` | 原序／按需 | 均为 15/15/15/15 | `inc` 均为 1/1/1/1 | 两版均为直线 15 条，`inc +0x10` 无条件执行，选择由 `cmovne` 完成 |

U8 的插桩轨迹按 SI 省掉一次加法，未插桩 O2 的加法次数和总指令数均相同。U32 每四拍各省一条 `div`，商和余的总指令数分别增加 15 和 22。用站点数构造一个可换的估价示例，每条其他指令权重为 1，每条 `div` 权重为 `w`。商的四拍成本为原序 `80 + 4w`、按需 `96 + 3w`，严格收益条件为 `w > 16`。余为原序 `84 + 4w`、按需 `107 + 3w`，严格收益条件为 `w > 23`。U8 两版每拍均为 15。`w` 是假设权重，样本仅测站点命中。商与余各用独立夹具，未来同图中由一条机器指令共同产生的商/余需要合并估价。

## 复跑

使用 Bash、MinGW GCC、GNU objdump、GDB 和 Win64 的 `simplexc_cli.exe`。`--obj-out` 经固定 LLVM `default<O2>` 后生成 COFF。此样本的 CLI SHA-256 为 `5f2de79b91483ede7db648c30258cd672eebe347aac335adaa6f4449f647b6bb`，同目录 `LLVM-C.dll` 为 `46a13915e925a41e18714c152896fe1ea2d4cee3a6def0865fddc6b5ac8a5d81`。[O2 落码](../../simplexc/codegen/llvm_ffi.cc)

```bash
set -eo pipefail
cli=/d/home/code-proj/Agent/proj/tc/tc-toolkit/simplexc/build/simplexc_cli.exe
work=tmp/shared-run/plan-search
mkdir -p "$work"
g++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror \
    native/si/{run_plan,demand_plan,demand_plan_search_test}.cc -o "$work/demand_plan_search_test.exe"
"$work/demand_plan_search_test.exe" | tee "$work/search.log"
bash native/si/check_demand_plan.sh "$cli" "$work/legacy" > "$work/legacy.log" 2>&1
bash native/si/check_u32_divmod.sh "$cli" "$work/divmod" > "$work/divmod.log" 2>&1
bash native/si/check_demand_plan_search_sites.sh "$work" | tee "$work/sites.log"
```

站点脚本为每个产物留下 `*.sites.asm`、`*.site-map`、`*.sites.gdb` 和含逐站点命中的 `*.sites.log`。既有 U32 检查同时核对输出整页、除零和高位输入，并验证额外无条件读者使四拍 `div` 命中回到 `1/1/1/1`。[U32 判据](../../native/si/check_u32_divmod.sh) · [搜索判据](../../native/si/demand_plan_search_test.cc)
