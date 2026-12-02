# 选择／驱动网络离线筛选

2026-12-02。simplexc/O2 新增默认关闭的 `--selection-networks`，普通 DLL 使用 `[opt] selection_networks = on`。两项总线优化在同一份原始 HIR 上完成证明。关闭新项时，归档 RV32IM 四开产物的 blob、入口和外部桩表均与发布归档逐字节相同。

## 命中与行为判据

RV32IM 请求 2 命中 24 条网。四组分派分别属于 `vid1227`、`vid1383`、`vid1648` 和 `vid2860`。`vid1383` 六路共下沉 20 条只供某个选中臂使用的纯整数定义。`vid2860` 合并共享译码的后六路。`vid1648` 的八路使能可能重叠，传入同一个稳定值即可合并。旧互斥证明仍单独选中 `vid1726` 和 `vid2730`。寄存器堆 rs1 和 rs2 在此板各接一个单驱动网，混合内存及设备驱动的 `vid2154` 保持原序。

独立夹具覆盖 32 位同译码三路寄存器读、夹在驱动间的负载与缓存、全关、同值重叠、一组可合并驱动与后续不同值驱动的冲突、OR/AND 早读、按引用改写及刷新。启用前后各通过 320 次整页比对。原有总线六个夹具均通过。离线 DLL 回归通过 12 个 case，包含同进程 32 种开关组合与 CLI 比对，以及删键、无效值和重启用。

两份未插桩 RV32IM 产物使用原始程序镜像和实际设备 RAM。262,144 拍的 5 个提交点、18 拍诊断 ROM 的逐拍提交、最终 32 个寄存器和 7 个内存区 SHA-256 一致。`rand-1` 真实 SI 零命中，两臂产物完全相同。

| RV32IM 产物 | blob SHA-256 | 入口 |
| --- | --- | --- |
| 四开 | `c5035756e81a58b6d9e44623fb05a1b46f12f1e2bddbe20c5042e368455208e1` | `0x5850` |
| 四开加选择网络 | `5306c31e3642da99812b9b3164980cd4bb01a092f41c979116f2bdfab9c1bc90` | `0x5870` |

## 真实 RAM 短宿主

新离线宿主进程逐轮从复位推进到目标 150,000,000。仿真线程固定逻辑 CPU 19，等待拍号和空闲状态发布后取墙钟耗时。先一对四开自比，随后按 AB、BA、AB、BA 运行，再一对四开自比。每轮校验活动 RAM，所有轮次的最终提交与区摘要一致。

| 配对 | 四开 Mtick/s | 加选择网络 Mtick/s | 速率差 |
| --- | ---: | ---: | ---: |
| A/A | 57.850 | 60.731（四开） | +4.98% |
| AB | 61.479 | 68.836 | +11.97% |
| BA | 61.800 | 67.499 | +9.22% |
| AB | 61.968 | 68.171 | +10.01% |
| BA | 62.035 | 68.701 | +10.75% |
| A/A | 61.777 | 62.399（四开） | +1.01% |

四对 AB/BA 的速率中位数为 61.884 → 68.436 Mtick/s，配对增益中位数 **+10.38%**。数字适用于当前主机的离线筛选。仍缺实机吞吐验收和会命中的非 CPU 板。

## 复跑

在实现工作树根运行，主树只提供归档和工具链。`tmp/selection/` 中的日志与助手脚本随本地工作树保留。`fixtures-review`、`legacy-review` 和 `screen-review` 需要是新目录。

```bash
main=/d/home/code-proj/Agent/proj/tc/tc-toolkit
export TC_LLVM_DIR="$(cygpath -am "$main/simplexc/.deps/llvm")"
export TC_GAME_DIR="$(cygpath -am "$main/tmp/si-feedback/rv32im-v6-02/game")"
python -B simplexc/tools/build.py simplexc_cli objs hook
python -X utf8 -B simplexc/tools/check_selection_networks.py --work tmp/selection/fixtures-review
python -X utf8 -B simplexc/tools/check_exclusive_buses.py simplexc/build/simplexc_cli.exe tmp/selection/legacy-review
python -X utf8 -B simplexc/tools/hook_offline.py
bash tmp/selection/compile.sh baseline
bash tmp/selection/compile.sh candidate --selection-networks
rg 'dispatches=[1-9]|exclusive-buses' tmp/selection/candidate.log
for arm in baseline candidate; do
  bash tmp/selection/replay.sh "$arm" 0 31 2047 65535 262143 > "tmp/selection/$arm.ram.log" 2>&1
  bash tmp/selection/replay.sh "$arm" {0..17} --fixture --reset > "tmp/selection/$arm.rom.log" 2>&1
done
bash tmp/selection/screen.sh tmp/selection/screen-review
python -X utf8 -B tmp/selection/compare.py tmp/selection --screen tmp/selection/screen-review
```

原始筛选轮次保存于 `tmp/selection/screen-150m/`，整理输出是 `tmp/selection/verification.txt`，DLL 回归原始输出是 `tmp/selection/hook-final.log`。

## 与 LLVM 译码分派组合

在 `ec44de3` 上组合两个独立开关。`--selection-networks` 先处理 HIR，`--decoder-dispatch` 再处理 LLVM IR。CPU 3 真实 RAM 短宿主每轮 150,000,000 拍。两对同臂测量差为 +0.54% 和 −1.64%。四对译码分派开 → 两项开的配对增益中位数为 **+23.53%**，速率中位数 63.362 → 78.191 Mtick/s。四对选择网络开 → 两项开的配对增益中位数为 **+49.98%**，速率中位数 52.406 → 78.504 Mtick/s。四臂真实 RAM 的五个提交点和 18 拍诊断 ROM 各拍均一致，所有计时轮的终态一致。

| 附加开关 | RV32IM blob SHA-256 | 入口 |
| --- | --- | --- |
| 无 | `c5035756e81a58b6d9e44623fb05a1b46f12f1e2bddbe20c5042e368455208e1` | `0x5850` |
| `--decoder-dispatch` | `1c59f3d5646437753ce609a6907e5065863f11ec81ff888ce2e8161b1b20f3a3` | `0x65d0` |
| `--selection-networks` | `5306c31e3642da99812b9b3164980cd4bb01a092f41c979116f2bdfab9c1bc90` | `0x5870` |
| 两项 | `59c4718866b07931c622e0684569274b85215aba2882ce835b539e5608941583` | `0x6770` |

```bash
main=/d/home/code-proj/Agent/proj/tc/tc-toolkit
export TC_LLVM_DIR="$(cygpath -am "$main/simplexc/.deps/llvm")"
export TC_GAME_DIR="$(cygpath -am "$main/tmp/si-feedback/rv32im-v6-02/game")"
python -B simplexc/tools/build.py simplexc_cli objs hook codegen_selftest
simplexc/build/codegen_selftest.exe
python -X utf8 -B simplexc/tools/hook_offline.py --case hir-options
mkdir -p tmp/decoder-selection
simplexc/build/simplexc_cli.exe --src "$main/tmp/si-feedback/rv32im-v6-02/request/request.si" \
  --stdlib simplexc/corpus/stdlib_prefix.si --objs-dir simplexc/build/objs \
  --out tmp/decoder-selection/both.bin --verbose \
  --exclusive-buses --fold-bit-broadcasts --division-demand --multiply-demand \
  --decoder-dispatch --selection-networks
```

本地集成工作树中的四臂产物、回放与比较脚本见 `tmp/decoder-selection/`。从该树可直接复跑。

```bash
bash tmp/decoder-selection/compile.sh
for arm in four decoder selection both; do
  bash tmp/decoder-selection/replay.sh "$arm" 0 31 2047 65535 262143 > "tmp/decoder-selection/$arm.ram.log" 2>&1
  bash tmp/decoder-selection/replay.sh "$arm" {0..17} --fixture --reset > "tmp/decoder-selection/$arm.rom.log" 2>&1
done
bash tmp/decoder-selection/screen.sh tmp/decoder-selection/screen-review
python -X utf8 -B tmp/decoder-selection/compare.py tmp/decoder-selection tmp/decoder-selection/screen-review
```
