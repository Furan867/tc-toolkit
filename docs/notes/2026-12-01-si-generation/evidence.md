# 证据索引与复算

正文见 [TC-SI.md](TC-SI.md)。仓库路径以 `tc-toolkit` 为基准。归档均为固定构建历史资料。`check.py` 只读取 PE、已存事件和 SI，并将跳表写在脚本所在目录。

## 复算

从 `tc-toolkit` 根目录运行以下命令。若从别处运行，在脚本路径后传 `tc-toolkit` 的绝对路径。

```bash
research=docs/notes/2026-12-01-si-generation
python -B "$research/check.py" > "$research/check.log"
```

预期 `PASS`。两份样本记录数 `53/692`，端口正文 `147/1913` 项，refresh 与 run 各自块数 `53/692`。PE 跳表为 `105` 项、`78` 个目标，`26` 项共享 `0x140227e30`。本目录的 `dispatch.tsv` 和 `check.log` 留作复查。Counter 指定 request 4，通过事件关联与字节断言选定。旧 `archive_stream_v6.py check --topology` 对 Counter 的板卡白名单判据未命中，故这里使用严格的请求号、会话及二进制一致性验证。RV32IM 为 request 2。两个历史采集的 EXE 指纹相同，且编译器摘要一致。端口分组数据可查看日志 `Counter: port +8 value 295 members` 与 `RV32IM: port +8 value 2154 members`。

`request.asm`, `pre.asm`, `gen.asm`, `emit.asm`, `connect.asm`, `in.asm`, `out.asm`, `store.asm`, `lookup.asm` 是下文用来标记反汇编窗口的文件名。按 VA 可以从原 PE 重取对应指令，例如：

```bash
E='tmp/bench-sim/feedback-live-03/game/Turing Complete.exe'
sha256sum "$E"
objdump -d --start-address=0x14022874a --stop-address=0x14022883e "$E"
objdump -d --start-address=0x14001e650 --stop-address=0x14001e675 "$E"
objdump -d --start-address=0x1400c7c70 --stop-address=0x1400c805a "$E"
```

## A. 调用边界与生成外围

| 证据 | 定位 |
|---|---|
| 固定编译线程内的调用 | `request.asm` 的 `0x14025f4b3`, `0x140260f1e`, `0x140260f7e` |
| 两个模式数值与缩进 | `gen.asm` 的 `0x14025c02c/041/0a9`，`0x14025c142/148/1b4` |
| run 头、可选输入、可选测试、拍后尾部 | `gen.asm` 的 `0x14025c104`, `0x14025c135`, `0x14025ce90`, `0x14025cf6f`，对应字符串描述符见 `tmp/gen-seam/e2/evidence.md` §8 |
| 停机和刷新真实位置 | Counter SI `1208`, `1249`, `1668`, `1727`, `1821`, `1865` |

两模式第 2 个机器参数均取同一个栈槽 `0x138(%rsp)`，第 6 个机器参数均传当时的 `%rbp` 上下文。第 4 个机器参数使用同一个临时聚合体的地址，调用前均有组装。`emit_run_after` 捕获的文本前缀在 Counter 结束于对输出对象的更新，后续 `check_output` 和 `cycle` 为外围。可选段和发射体边界以快照做交叉验证。

## B. 同请求归档与偏移

- Counter 根 `tmp/si-feedback/counter-v6-02b/request`，事件 `34–43`。RV32IM 根 `tmp/si-feedback/rv32im-v6-02/request`，事件 `12–21`。`request.si` SHA-256 分别为 `8a2a31b9c6f207b3303df05fdf169240b48db3bf2f599fd12738d67b785062ea` 与 `959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950`。
- `tmp/si-generation/stream_capture_v6.h:160` 的 `sc_preorder` 与 `:234` 的 `sc_generate_enter` 定义捕获范围。每事件先是 56 字节头 `<8s6Q>`，余下为 body。`preorder_return` 的下标序列头在 `body+24`，元件表头在 `body+24+0x80`，记录正文从 `body+24+0xc0` 起。`generate_enter` 的元件表头在 `body+0x50`，正文从 `body+96` 起。
- 端口块从 `body+96+N*0x238` 起。小端块头 `<IBBH>` 后额外占 4 字节，正文从块头起始 `+12` 起。`sc_ports_append` 用记录中的 seq 长度拷贝，原生读取从 payload `+8` 开始。两样本端口块完整覆盖每条记录的入口和出口，解析不剩字节。
- `generate_return` 为 phase 8，编译输入为 phase 9。`emit_*_after` phase 5/7 存 SI 前缀。phase 4/6 有参数摘要和采集附带的记录，首字为调用返回地址，不能用字符串前缀规则解读。函数 `sc_emitter` 在同一头文件 `:297`。
- 两样本的注释下标、永久 ID 与记录表逐项相符。RV32IM 的 `490,495,649,654,659,664,669,674,679,684` 的注释位宽是 `-9223372036854775808`，旧正则漏计了这些条目。下标数组的独立取证见 [顺序取证](../2026-12-01-emission-order/README.md)。

## C. `preorder` 的生产者

| 对象 | 从 `pre.asm` 复查 |
|---|---|
| 拷贝、追加 LATE | `0x140180e57–75` 两次拷贝。`0x140181913` 调取负，`0x14018194a` 追加记录。`0x140184071`, `0x1401843c0` 有其他追加路径，不能仅凭这两地址将所有追加解释为取负。 |
| 尺寸和连接 | `0x140182dea`、`0x140182ed2/ef7`。`connect.asm` 内调用 `contains`、查表、比较、`add`、`incl`。 |
| 层式排程、输出序列 | `0x1401847b4` 调 `handle_cluster`，`0x14018573b/769` 排序，`0x1401857dc/825` 拼接，`0x140185834` 写入工作 `+0x170`，`0x14018588e–8a2` 做长度比较和环诊断分支，`0x1401858b1–8cd` 把工作 seq 输出至结构体起始。 |
| 分配和评分 | `0x140180e99` 重置分配索引，`0x140185a95`, `0x140185b0a`, `0x140187dd8` 调分配。`0x14018650e–51d` 出记录表，`0x140186541` 出分配上界，`0x1401877f8–80f` 写关键路径结果。工作节点标记可从 `objdump` 复查 `0x14017fef0`。 |

关键链标记和顺序的调用者转交以 `tmp/gen-seam/e1/evidence.md` 的指令定位为索引，本轮补上了 `0x1401858b1–8cd` 的生产者。旧临时基线将位宽和连网全归于 `preorder` 之前，也将 `+0x50` 端口项与工作表字段混同，分别可用以上调用和下一节的原点证明校正。

## D. 上下文、端口与跳表

- `gen.asm` `0x140251f07`、`0x140251f36–45` 建立 `ctx` 并复制序列。`0x14025307f–0d5` 预扫。同一序列在 `emit.asm` `0x140226e43` 取得长度，`0x140226e9a–ea6` 取下标，`0x140226ebf–ed5` 从元件表取副本。
- `emit.asm` `0x140227220–29d` 为 `PROTOTYPES` 和相对跳表，基址 `0x140534a60`。`check.py` 把 RVA 映射到 PE 原始节并按有符号 i32 解目标。真实名称来自同请求注释与记录的交叉校验，避免枚举文本和原生 kind 差一位。代表映射 `4 AND → 0x140239e07`, `12 switch bit → 0x140238fe0`, `25 switch word → 0x140236c0d`, `39 register word → 0x14022a8d8`, `42 MUX → 0x140238a60`, `55 delay line word → 0x14022a814`。
- `in.asm` `0x14021eca0–ad` 的计算式加上 `0x14021ecb1` 的 `+8`，对齐 `sc_ports_append` 的正文拷贝位置。`0x14021ece7` 保存首字节，加上 `0x14021ecde` 和 `0x14021eceb` 三字取数，表明首字节 tag 与后一份描述分开。输出侧 `0x14022874a–794` 重复这个地址模型。旧临时复核给原生 `+0x48` 指令贴了越界标签，系原点差一字所致。
- 描述相等函数 `0x14001e650` 依次比较 `+0/+8` 两字及 `+0x10` 字节，`lookup.asm:0x14005f729/80d` 分别调 hash 和该比较。`0x1400c7f0d` 直接读 `desc[0]`，`0x1400c7f64` 写 `id` 前缀。`0x1400c7c86–8f` 实现上界及 `desc[0]+i`，`0x1400c8050–54` 实现减一。以上地址中的 `desc` 起点对应归档端口 `+0x08`。

## E. 生成期可变状态

| 内容 | 静态证据 |
|---|---|
| 集合和全局清零 | `emit.asm` `0x140226ddd–e3c`。对两个集合的读取在 `in.asm` `0x14021ee54/eff6`，对第一组的写在 `store.asm` `0x140223fa7–ab`、`0x14022473c–53`，对第二组的写通过 `emit.asm` `0x140226e0a–19` 保存的地址和 `0x140229042–5a`。 |
| 总线参与数预扫 | `gen.asm` `0x140253101/161–1ad` 取 `ctx+0x298`、测 tag、查键。`0x1402531d0/1ec/219` 写入初值 `(0,1)`。`0x14025372f–74d` 查旧项并加一。表值除计数字外的用途尚未闭合。 |
| 计数消费及最后驱动 | `emit.asm` `0x140227e34–44` 使普通尾部仅在 run 进入该端口扫描。`0x1402287b7–7f0` 查表并判一，`0x14022881d–83a` 将计数字减一。`store.asm` `0x140223903/94b` 测试并设置表值首字节。等于一的路径 `0x140228da0` 之后查集合，在 `0x140228e93`, `0x140228f08` 等位置拼 `if v… > and_field_…`。该静态路径与两份 run 总线的末段吻合。 |
| 宽度、无分配、mode 辅助分支 | `in.asm` `0x14021ed41/da8/dd6/dea/ee05/f659/f8c4/fb17`。输出侧见 `store.asm` 的 `0x140220f89`, `0x1402212b4`, `0x1402214f3`, `0x140223412`，分别涉及提前退出、ID、值槽、有效性槽。 |

`add_circuit_code` 反汇编下限 `0x140226d50`，结束于 `0x140251cec`，数值取自 `data/function_bounds.tsv` 并由入口和后续符号对照。早期只截取前几千字节或只按 `ctx` 的直接寄存器偏移搜，会漏掉辅助函数和从栈中取回的集合指针，无法证明集合未写。`0x140227e68` 是常见递增回边，完整的异常和跳过出口尚未枚举。

## F. 例子与实验边界

运行 `check.py` 可读 Counter `4/5/21/47/48/49/50/52` 以及 RV32IM `3/28/50/54/55/56/77/290/373/688` 的记录、端口和 kind。正文示例行号均指向 B 所列原始 `request.si`。真实总线证据另见 `tmp/si-generation/m2-circuit-graph-evidence.md:78`，其 RV32IM 报告独立展示五驱动和 RAM replay 关联。`docs/notes/2026-11-20-pre-simplex-graph-spike.md:17` 记录了更小反馈板的槽观察，`:18` 记录从重置已短路的小板，后者仅覆盖启动即冲突。

脚本的 OR/AND 穷举和延迟轨迹属于离线模型检查。真正的停机效果、动态发生冲突的刷新顺序、其他构建的布局和生产替代器的等价性，需要各自新增对照数据。
