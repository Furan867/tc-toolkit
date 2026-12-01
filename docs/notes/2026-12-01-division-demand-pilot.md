# 共享 U32 除法的离线按需试点

`simplexc_cli --division-demand` 在已解析的 HIR 中识别共享无符号 32 位商余。试点要求同一块内具有稳定到达版本的操作数、完整的读者路径和可提前读取的守卫。沿用 `demand_plan` 的严格读者拒绝与需求并集判据。已有 `SemanticGraph` 规划器使用按发射记录绑定的直接读者，本试点在 HIR 内追到实际效果。每块最多采纳一组，未获证明的候选保持原序。该选项默认关闭，仅 CLI 可用。

## 复跑

从本隔离树根运行。归档、LLVM SDK 和上批工作树是只读输入。构建及各轮输出落在本树。

```bash
main=/d/home/code-proj/Agent/proj/tc/tc-toolkit
prior=../pi-worktree-819ff34e-0b55-428e-bb62-5106f4964017-s0-0/tmp/shared-run/pure-reuse
pilot=tmp/shared-run/pilot
mkdir -p "$pilot/compiler-tmp"
export TC_LLVM_DIR="$(cd "$main/simplexc/.deps/llvm" && pwd -W)"
export TMP="$(cd "$pilot/compiler-tmp" && pwd -W)"
export TEMP="$TMP"
cmake --preset mingw -S simplexc
cmake --build simplexc/build/cmake --target simplexc_cli objs -j 5
python -X utf8 -B simplexc/tools/check_division_demand.py \
    --asset "$main/tmp/si-feedback/rv32im-v6-02" --pure-reuse "$prior" \
    --work "$pilot" --pairs 12 > "$pilot/result.log" 2>&1
```

运行器复用 `pure-reuse/probe.py` 的原始 RAM 校验、18 拍诊断 ROM 与寄存器预期，复用 `machine_sites.py` 对原版逐拍路径的校验。机器计数现场比对 COFF、blob 和宿主入口处的指令字节。GDB 对候选原归档和诊断 ROM 计数。原归档关闭臂用与上批字节一致的 O2 产物核对每条提交路径恰执行一次目标 `div`，乘以该臂的运行拍数。计时单独运行同样的 O2 产物。

```bash
root=$(pwd -W)
PYTHONPATH="$root;$root/simplexc/tools" \
    python -X utf8 -B "$prior/analyze.py" "$prior" archive \
    > "$pilot/prior-raw-archive.log" 2>&1
bash native/si/check_demand_plan.sh simplexc/build/simplexc_cli.exe \
    "$pilot/native-demand-regression" > "$pilot/native-demand-regression.log" 2>&1
```

## 已复跑

| 输入 | 关闭 | 开启 | 可见状态 |
|---|---:|---:|---|
| 原归档 RAM，262,144 拍 | 262,144 次 | 0 次 | 同一 PC/取指/下一 PC、寄存器、7 个映射区摘要 |
| 诊断 ROM，18 拍 | 18 次 | 11 次 | 相同终态，签名、无符号高位和除零的寄存器预期通过 |
| 加无条件读者的诊断 ROM，18 拍 | 18 次 | 18 次 | 诊断报拒绝，blob、入口和跳板表字节相同 |

原始归档关闭臂 SHA-256 `0a386bbc9ee4a43b28e5bcfa48a4c8f715f9628fa47ed61486c82efa3cca082f`。目标位点分别为 `tc_main+0xe53`、`+0xe50` 和两条反例的 `+0xe27`。具体输出见 `*.compile.log`、`*.sites.json`、`*.asm`、`*.debug.log` 与 `*.jsonl`。额外的无板名夹具自动命中商余，操作数重赋值、守卫重赋值、未知调用与严格读者分别回退并产生相同 blob。原始逐拍文件重分析得到 262,144 拍均无需求。

## 配对耗时

每项 12 对，交替运行次序。每臂由同一离线宿主重置后运行，使用墙钟和 `QueryThreadCycleTime`。表中的变化为每对开启相对关闭的差值中位数，总复跑约 53 秒。

| 输入 | 墙钟中位数，关闭 → 开启 | 配对变化及范围 | 客线程周期配对变化 |
|---|---:|---:|---:|
| 原归档 | 10.575 → 10.415 ms | +1.53%，−11.04% 至 +14.61% | −0.40% |
| 诊断 ROM | 2.845 → 2.854 ms | +0.15%，−56.14% 至 +137.93% | +0.06% |
| 相同二进制的拒绝对照 | 2.721 → 2.710 ms | +0.31%，−16.89% 至 +77.22% | −0.74% |

宿主轮询和调度占 18 拍诊断的主要耗时，两次原归档 12 对复跑的墙钟差值中位数分别为 −1.65% 与 +1.53%。数据只支持目标除法次数减少，吞吐收益待长窗口同输入测量。当前状态判据覆盖这两份输入的终态，机器计数绑定同一归档构建，其他位宽和需要跨块证明的共享商余仍走原序。离线测试无需启动游戏。
