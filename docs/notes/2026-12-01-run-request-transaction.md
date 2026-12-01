# `mode_run` 整请求事务离线接线

固定游戏构建 `25294874`，隔离树基底 `6988394`。用已核窗口 `counter-v6-02b` request 4 和 `rv32im-v6-02` request 2 复跑。两份归档的 `generate_return` 和 `compile_input` 与各自完整 `request.si` 逐字节相同。`check_run_transaction.py` 从核定的半开区间取外围，C++ 测试只在原请求回调里读取完整的原 `request.si`。Counter 的动作与绑定复用已验桥接器，RV32IM 传入真实记录、端口和观察动作，在未支持的端口形态处拒绝。两份输入的动作来源均为 `observed_region`。

每个试验都调用同一个 C++ 事务入口。候选回调以 simplexc 默认 O2 编译完整候选。原请求回调重放同窗完整 SI，再在独立子进程内调用归档旁的原厂 `compile_real.dll`，`flags=0`。测试目录中的 `published.si`、`published.bin` 和入口来自唯一一个返回值。下面的次数是离线测试回调的调用次数。

| 试验 | 候选编译 | 原请求回放 | 返回值判据 |
|---|---:|---:|---|
| Counter | 1 | 0 | 完整候选进入 O2。refresh、序言和 run 收尾字节逐一保留。 |
| RV32IM | 0 | 1 | 原稿及原厂产物。第一处拒绝是记录 2 的 `in2`，网 1、宽 0、kind 54。 |
| Counter 注入编译失败 | 1 | 1 | 候选 SI 与成功臂相同。故障 stdlib 使 CLI 返回 1。返回完整原稿及原厂产物。 |
| 随后 RV32IM | 0 | 1 | 原稿和入口与前一次 RV32IM 相同。发布字节与当次原厂编译输出相同。 |
| Counter 注入坏入口 | 1 | 1 | 候选编出机器码，测试调坏返回的入口。发布对照只见原稿与原厂产物。 |
| Counter 错请求 | 0 | 1 | 拒绝跨请求的准备数据，返回当前请求的原稿及原厂产物。 |
| 随后 Counter | 1 | 0 | 候选 SI、产物及入口与首次成功相同。 |

复跑命令见 [`native/si/README.md`](../../native/si/README.md#整请求事务复跑)。隔离树的验收目录在 `tmp/shared-run/transaction/`。`transaction.log` 逐次记录回调、原厂输入摘要和失败诊断，`publications.json` 绑定所选源码、机器码和入口。同一 Counter 候选进入离线关卡宿主，与完整原稿在固定 O2 下达成 383 拍一致。无探针加载的候选 blob 和入口与事务返回的发布对完全相同，探针版逐拍比较回放、输出、有效位、缓存及提交状态。宿主加载证据见 `counter-o2/candidate.log`。

一次 RV32IM 复跑的两个原厂子进程加载 DLL 的基址不同。用 `simplexc/tools/classify_abs_addrs.py --pair` 比较 `final/coverage/published.bin` 和 `final/after-failure-rv32im/published.bin`，23 个 `movabs` 立即数差固定为 `0x22B20000`，未分类差异为 0。验收对每次回退逐字节核对当次编译产物，跨进程分别核对源码和入口。

## 生产放行前的缺口

| 边界 | 已定位的交接 | 启用前还须验明 |
|---|---|---|
| 请求与 `preorder` | `process_request` 的 `0x14025f4b3` 调 `preorder`。返回块 `+0/+8` 指向原序，`+0x80/+0x88` 指向记录表。`generate_source` 第五机器参数转交原序，深拷到 `ctx+0x50/+0x58`。 | 在同一活请求内受控复制实际数组、记录、相位、跳过条件、端口含哨兵和描述、状态和缓存槽、配置及设备绑定。将构建、进程实例、请求窗、记录和端口证据绑定。现有离线身份含原稿 SHA-256，成功路径在跳过原 run 时无法预先得到本请求完整原稿摘要。生产适配需闭合请求窗身份与候选 SI 后验摘要的交接。以原样 `preorder` 保持布局、评分和诊断。 |
| refresh 与外围 | `generate_source` 在 `0x14025c0a9` 发 refresh，在 `0x14025c1b4` 发 run。`0x14025c1b9` 开始读取 run 的返回 Nim 字符串，后续继续生成外围。 | 需要 run 调用点上同请求的替代返回和完整后缀生成，及 Nim 字符串分配、所有权、正常与异常清理证据。须核对 `ctx+0x18/+0x60`、两组描述集合 `+0x20/+0x38`、共享驱动表 `+0x298`、`level_used_input` 和 `level_used_outputs` 的替代终态，以及跨段符号、状态、I/O、关卡检查、停机、推进与调速契约。离线缓存的外围没有覆盖这些生成期副作用。 |
| 回退所有权 | 当前 C++ 入口持有候选文本和产物。覆盖拒绝或具备清理保证的编译错误转入一次完整原请求回调。 | 需要原请求恢复点。覆盖不足、外围校验或候选编译失败时，应证明丢弃候选生成上下文、临时产物及任何进程级改动后，原请求从一致的起点进入原生成和编译发布链。验证原 `preorder` 状态、refresh 的跨模式状态、请求计数、上一 JIT 及下一请求。 |
| 编译及发布 | `0x140260f7e` 将生成结果交给 `handle_request_compile_and_run`。`0x14021d004` 间接调用 DLL 的 `compile`，取回产物后在 `0x14021d0f5` 启动 JIT 线程。`0x14021cce9` 将代码拷到执行映射，`0x14021ccf3` 计算入口，`0x14021ccfe` 跳转。 | 需要在启动 JIT 之前择一交付同请求的源码、实际编译输入、完整返回 ABI 和产物。闭合 flags、stdlib、运行时、地址与模块身份、错误字段、blob 头、入口、尾部 padding 和释放方。在线编译器不可恢复故障须隔离，现有转发器的后端回退只复编它收到的同一份源码。在 `compile` 拦截时原 run 已经执行。候选放行须在请求窗绑定生成调用数、实际编译输出和 JIT 映射的代码摘要及入口。 |

实际放行判据由测量者在授权窗口复跑。独立成功须同请求观测原 run 发射次数为 0 并匹配真正加载的候选。覆盖拒绝与注入编译失败各须观测一次完整原请求，下一请求的编译与采用须独立闭合。本次使用的两份归档取证只到编译输入，在线发布接点及原 run 调用数尚待闭合。

静态复核可从同一个归档 EXE 运行下列命令。当前请求的实测身份及边界取 [生成机制](2026-12-01-si-generation/TC-SI.md)、[原生顺序审计](2026-12-01-emission-order/README.md) 和 `services/bench_evidence.py` 的 `match_live_capture`。

```sh
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
exe="$main/tmp/si-feedback/counter-v6-02b/game/Turing Complete.exe"
sha256sum "$exe"
objdump -d --start-address=0x14025c040 --stop-address=0x14025c240 "$exe"
objdump -d --start-address=0x140226d50 --stop-address=0x140226e67 "$exe"
objdump -d --start-address=0x140260ef0 --stop-address=0x140260f88 "$exe"
objdump -d --start-address=0x14021cfd0 --stop-address=0x14021d104 "$exe"
objdump -d --start-address=0x14021cc60 --stop-address=0x14021cd07 "$exe"
```
