# 在 `.si` 生成前取得电路：独立执行验证

**结论**：游戏已经完成自定义元件展开和连网，进入 `add_circuit_code` 时还保有元件、端口、驱动数、状态槽和重放槽。可沿用游戏前端，不必先重写存档加载和网表展开，也不必反读 `.si`。验证了有限电路的独立执行，不是吞吐结论。

## 真实输入

- build `25294874` 的 `generate_source` 从 `0x14025c0a9`（刷新）和 `0x14025c1b4`（运行）调用 `add_circuit_code`。第 2 个机器参数是展开后的元件序列：长度 `+0`、payload 指针 `+8`、元素从 payload `+8` 开始，步长 `0x238`。`0x140226d7b`–`0x140226ecb` 可查。元件的输入/输出序列在 `+0x30/+0x40`、状态描述在 `+0x50`、设置序列在 `+0xa8`；复制函数 `0x1400c8100` 与 `0x1400c6640` 给出偏移和端口步长 `0x50`。布局是当前构建证据，不是跨版本契约。入口见 `../repos/tc-modloader/docs/research/component-pipeline.md` §3、§12.5。
- `tmp/route-validation/live/fixture/graph_probe.c` 在私有进程内只读捕获；同一次 `generate_source` 调用配对图和 `.si`。`capture.graph-rv/graph_02.tsv` 有 692 个展开槽（含空槽及晚阶段节点），与配对源的 RAM/主读端口 ID 一致，配对源归一化地址、冲突线编号和静态评分后匹配 `rv32im-1119`。网 `2154` 的 5 个 32 位驱动为元件 `3/28/54/55/56`，重放槽 `2179/2174/2169/2159/2164` 各自独立。结构证明驱动关系，不证明它们互斥或重放可删。
- 无人启动、加载与关闭复验成功；使用捕获模式时不向窗口发键。单独的参考测频复验 `run.hardware-recheck/accept.txt` 因窗口未在前台按约定中止，不是加载失败。`run.graph-{rv,small,const}/shutdown.txt` 均为 `gone True`，玩家原档 SHA `2ca9f437…` 未变。

## 如何复验

目录 `D=tmp/route-validation/live/fixture`。探针构建：`gcc -std=c17 -O2 -Wall -Wextra -Werror -shared -I . "$D/graph_probe.c" native/build/hook/libnative_hook.a -o "$D/graph_probe.dll"`。`python "$D/spike_board.py"` 只在未创建小电路 profile 时运行一次；它拒绝覆盖已有电路。捕获：`PROBE_DLL=graph_probe.dll CAPTURE_ONLY=1 FIXTURE_HOME_KIND=home-small TAG=<新标识> bash "$D/run.sh"`；另有 `home-conflict` 及原来的 `home`。私有游戏必须未启动才会运行。

离线用 `spike_eval.py <capture>/graph_02.tsv <目标拍...>` 生成 `prediction.jsonl`；独立执行器只读图，按网依赖决定计算顺序，不采用旧语句顺序。对照侧用 `simplexc/build/simplexc_cli.exe --src <capture>/source_02.si --stdlib simplexc/corpus/stdlib_prefix.si --out <capture>/oracle.bin` 编译同一次游戏生成的源。`PYTHONPATH=. python "$D/spike_oracle.py" <capture> <prediction.jsonl> <CLI输出的十六进制入口> <状态偏移> <缓存偏移> <目标拍...>` 在宿主比对拍数、状态、刷新缓存及引脚重放；不要在另一个游戏进程内运行这些产物。

- `capture.graph-small/oracle.log`：NOT 与一位延迟线反馈，`0x490 260 261 0 1 2 3 4 5 6 7 8 64 101` 全过。把拍间反馈识别为取反，用奇偶性直接算一段的终值和最后一拍的旧值；观测点之间的 102 次逐拍求值换成 11 次更新（工作量，不是速度）。反转节点输入顺序也通过。`wrong-cache.log` 证明把旧值写错会在第一个检查点被拒绝。
- `capture.graph-const/oracle.log`：0 与 1 两路同时驱动，`0x530 262 263 8 16` 全过；从重置就有冲突，两次 run 都停在 `-1`，逐驱动缓存和诊断 `(元件、引脚、值、线)` 集合匹配。这里不宣称已核对诊断顺序、冲突网的显示值或运行途中出现冲突。
- 下一项验证：对真实的有状态或多驱动热区域，测同构建、同电路的现有 `simplexc` 与独立后端 `mode_run`，同时核对中途观察、动态冲突和内存读写顺序。两个小夹具不证明任意电路语义或整体加速，也不足以选 CIRCT / XLS / 自定义表示。
