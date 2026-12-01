# Counter 和 RV32IM 的独立发射顺序取证

## 旧档审计

| 固定档及请求 | `preorder_return` 正文 | 两模式注释数 | 无 SI 语句的块（refresh/run） |
|---|---:|---:|---:|
| `counter-v6-02b` 请求 4，事件 36 | `216 + 53 × 0x238 = 30320` 字节 | 53 / 53 | 3 / 1 |
| `rv32im-v6-02` 请求 2，事件 14 | `216 + 692 × 0x238 = 393272` 字节 | 692 / 692 | 113 / 96 |

两份文件在元件记录表末尾结束。两个 `preorder_enter` 正文都只有 216 字节，包括第三参地址、`{len,payload}` 和预清零的第八参输出块。第三参长度为 173/321，指针解引用所需的字节未保存。固定 EXE 在 `0x140180d2d–3a` 还读取其他入口实参，`0x140180e57–94` 复制工作输入。`0x1401847b4` 调用 `handle_cluster`，`0x14018573b/769` 排序两个待办数组，`0x1401857dc/825` 拼接，`0x1401858b1–cd` 复制结果。现有档案没有这些待办数组，也没有能直接重放该函数的全部入口参数及指向对象。板存档和已准备的端口表不足以验证前驱选取、分层和并列项的原生处理，故预拓扑重建的候选保持拒绝。

`rv32im-v5-01` 和 `rv32im-v6-01` 都有规范化源码命中同板的请求 2，其 `preorder_return` 与 v6-02 一样在 393272 字节处结束。早期 `archive-01/02/03`、`red-01` 只有 192/232 字节的 preorder 快照。`tmp/route-validation/live/fixture/capture.graph-rv/{graph_02.tsv,source_02.si}` 同次生成配对，源码规范化命中 RV32IM。其 `graph_probe.c:save_graph` 从 `i=0` 按 `data+8+i*0x238` 依次读表。旧 `tmp/rep_preorder.cc` 的设施捕获只保存 8 个机器参数槽。两份主样本的原生序列地址区间与采到的记录表及端口内存区间均无重叠。扫描和区间检查保存在本树 `tmp/shared-run/pilot/{inspect,capture-ranges}.log`。

同板的 refresh/run 注释顺序完全相同。每个注释的永久 ID 与同请求记录表匹配，连无语句记录也有注释。例如 Counter 的 `com_none`（下标 0）在两模式都是第 51 个位置（从 0 计）。RV32IM 的 `com_none`（下标 0）都在第 691 个位置。历史漏计的十条来自负位宽注释。范围以 `emit_*_before/after` 为界，无语句的判定忽略空白和注释。观察工具逐条报告这些位置，只有读到原生数组并核对成功后才报告 `native_position`。

## 在隔离树复验

以下命令以当前子任务工作树为根，`tc_root` 指向安装归档的主树。四次工具调用均在 0.12–0.15 秒完成。`--observe-only` 得到 `observations_only`，两份旧档的默认验证均返回 1，输出 `reject: preorder_return 缺下标正文`。

```bash
tc_root=../../../tc-toolkit
for row in counter:counter-v6-02b:4 rv32im:rv32im-v6-02:2; do
    IFS=: read -r board folder request <<< "$row"
    archive="$tc_root/tmp/si-feedback/$folder/request"
    python -X utf8 -B -m tools.check_si_emission_order "$archive" \
        --board "$board" --request "$request" --observe-only
    python -X utf8 -B -m tools.check_si_emission_order "$archive" \
        --board "$board" --request "$request"
    test "$?" -eq 1 || exit 1
done
```

## 捕获格式和离线测试

仍用 `TCSTRM04` 的事件头、阶段、SHA-256 和请求窗口。在 `preorder_return` 的记录表之后追加 `TCORDER1` 和 `len × i64le`。数据取第八个机器实参所指对象的 `+0/+8` 序列头，从 Nim payload `+8` 读；读取失败走现有会话失效路径。`0x1401858b1–cd` 输出这个序列，`process_request` 在 `0x140260e8c–0x140260f1e` 转交给 `generate_source` 第五实参。`0x140251f36–45` 将它深拷到 `ctx+0x50/+0x58`，两次发射经 `0x140226e43/0x140226ea6` 取长度和下标。新增尾段只需要在生产者返回时读取一次。旧检查器继续认原有记录区和发射正文。固定旧档离线发射接口仍按已有事件摘要核准。

补丁适用于主树 `tmp/si-generation/stream_capture_v6.h`，原 CRLF 文件的 SHA-256 为 `997de7cc6a1254442b8b4ce4ea3e655d041b04e727980e458a5411a73bd1ba7d`。只在隔离树将复制件转 LF 后打补丁。夹具用本进程栈构造四个下标，含表中下标 0 的非首位置，并验证空序列、不可读指针和超大长度。C 写入后 Python 从经校验的流中原样读回 `[3,0,2,1]`。测试另拒绝无尾段、标记错误、截断、多余、重复、越界及与 SI 对照不符的排列。补丁应用和两次编译都已复验，夹具运行约 0.14 秒。

```bash
set -e
tc_root=../../../tc-toolkit
notes=docs/notes/2026-12-01-emission-order
mkdir -p tmp/shared-run/pilot
work=$(mktemp -d tmp/shared-run/pilot/recheck-XXXXXX)
mkdir "$work/fixture-stream"
sed 's/\r$//' "$tc_root/tmp/si-generation/stream_capture_v6.h" > "$work/stream_capture_v6.h"
patchfile=$(realpath "$notes/stream_capture_v6.patch")
(cd "$work" && patch -p1 < "$patchfile")
gcc -std=c17 -Wall -Wextra -Werror -I "$work" "$notes/preorder_order_fixture.c" \
    -lbcrypt -o "$work/preorder_order_fixture.exe"
TC_ARCHIVE_OUT="$(pwd -W)/$work/fixture-stream" TC_SESSION_ID=offline-fixture \
    "$work/preorder_order_fixture.exe"
TC_PREORDER_FIXTURE_STREAM="$(pwd -W)/$work/fixture-stream" \
TC_TOOLKIT_ROOT="$(cd "$tc_root" && pwd -W)" python -X utf8 -B -m unittest -v \
    tools.test_si_emission_order tools.test_si_archive tools.test_circuit_graph_data \
    tools.test_circuit_graph_cli
cp "$tc_root/tmp/si-generation/"{archive_probe_v6.c,window_bounds.h} "$work/"
gcc -std=c17 -O2 -Wall -Wextra -Werror -shared -I native/facility/include -I native/hook \
    "$work/archive_probe_v6.c" "$tc_root/native/build/hook/libnative_hook.a" \
    -lbcrypt -o "$work/archive_probe_v6_order.dll"
sha256sum "$work/archive_probe_v6_order.dll"
```

## 下次获授权后的采集范围

- 以固定构建 `25294874` 和原参考编译器启动私有副本。按现有流程分别进入真实 Counter 关卡的 `4-156g10t-1560n` 和 RV32IM 的 `architecture/Default`，每板取一个完整的目标编译请求。Counter 使用 `tmp/si-generation/m3-counter-entry/counter.json`，RV32IM 使用 `tmp/bench-sim-cases/rv32im.json` 及其子件镜像。预检核对补丁探针摘要，Counter 入口的探针路径及摘要写在该入口脚本的私有副本中。范围止于编译请求收尾。
- 保留两个新目录的原始 `events.log`、全部 `e-*.bin`、`collect.json`、板及探针摘要和私有退出记录。每个目标窗的 11 阶段从 `begin` 到 `end` 必须同会话、PID、请求号和线程。包括原版下标、生成端全端口块、两模式发射前后及生成结果与编译实收源码。新请求号从各自收据追认。
- 对每个目录运行下方命令。`verified` 要求原生数组是 `0..N-1` 的排列，并分别逐项等于 refresh/run 的完整观察顺序，含无语句块。预期 Counter 53 个下标、尾段 432 字节，RV32IM 692 个下标、尾段 5544 字节。板身份、同窗关联、字节完整性、端口或次序不符时保留原件并拒绝。取证结束仍需由各发射实现验证单条记录语义。

```bash
python -X utf8 -B -m tools.check_si_emission_order "$new_run/archive" \
    --receipt "$new_run/collect.json" --board "$board" --request "$request"
```
