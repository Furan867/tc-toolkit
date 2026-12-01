# RV32IM 加法、乘法与译码取证

build `25294874` 的 RV32IM request 2。归档源码 SHA-256 为 `959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950`，EXE SHA-256 为 `8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21`。判据重读 `generate_enter` 的端口和记录 `+0xe0`，分别验证完整 run 与 refresh 正文。`pins.tsv` 列出全部原始 pin、net、位宽、语义宽与 peer。

| kind | 记录 | 输入与配置 | 发布 |
| ---: | --- | --- | --- |
| 30 `add` | 167、185、191、207、289、331、346 | 数据宽取记录 `+0xe0`，本批为 U32。#331 进位接 U1 net 1505。其余六条进位针是 `net=1,bits=0`，使用零。 | U33 求和。out0 为低 32 位，out1 为第 32 位。 |
| 31 `mul` | 514 | 数据宽取记录 `+0xe0`，本批为 U64。 | out0 为 U64 乘积，按模 `2^64`。 |
| 44 `decoder_2` | 416 | pin0 固定 U2。 | out0–3 依次对应地址 0–3。 |
| 45 `decoder_3` | 166 | pin0 固定 U3，pin1 U1 为高有效禁止。记录 `+0xe0` 为 2。 | out0–7 依次对应地址 0–7，禁止时全为零。 |

7 个加法 carry-out、#416 的 out0 和 #166 的 out2/3 的原始端口宽为 2，均无 peer。run 和 refresh 对这 10 个端口都发布 U1。#416 的其余 3 个输出无 peer，原始宽为 1，refresh 仍为各端口写入两份 U1。#166 的其余 6 个端口在同请求有 U1 读者，逐端做发布与边界核验。

EXE 离线复核使用同归档 `game/Turing Complete.exe`。`objdump -d` 在 `0x140226e7e–0x140226eda` 将 `0x238` 字节记录复制到栈 `rsp+0x360`。加法分支在 `0x1402358a2–0x1402358c4` 读取 `rsp+0x440`（记录 `+0xe0`）并加 1，`0x140236179–0x1402361b3` 用 1 调输出发射器。乘法在 `0x14023b320`、`0x14023b36d` 使用同一记录字段，并在 `0x14023b41b` 至 `0x14023b428` 写入 ` * `。2 路译码在 `0x14023d3b2` 指定地址宽 2。3 路译码在 `0x14023c5f9–0x14023c610` 以 U1 读禁止针，在 `0x14023c644–0x14023c671` 以 U3 读地址针。

## 复跑

```sh
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
PYTHONPATH="$main/tmp/pydeps" python -X utf8 -B native/si/test_arithmetic_run_family.py \
    --run "$main/tmp/si-feedback/rv32im-v6-02" \
    --cli "$main/simplexc/build/simplexc_cli.exe" \
    --work "$main/tmp/shared-run/release-arithmetic/review"
```

共用驱动保留全部 53 个原始引脚，逐条结果写入 `o2/records.tsv`。10 个物理 U2 输出经同请求 run、refresh 和空读者边界核定后按 U1 计算，再以 U2 发布。带读者、证据缺失或宽度出错的包会拒绝。

归档 run 正文和共用图发射分别由固定 simplexc/O2 编译，各核对 10 条记录的 27 个输出与 102 组整页。输入覆盖单比特、最高位、全一和确定性随机向量，另穷举 3 路译码地址与禁止信号的 16 种组合，以及 #331 的进位翻转。20 条 run/refresh 正文变异均拒绝。O2 数值判据另以错进位位号和错禁止分支值验证。
