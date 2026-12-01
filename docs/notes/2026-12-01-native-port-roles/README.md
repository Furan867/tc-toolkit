# 原生端口角色与首因盘点

固定构建 `25294874`，RV32IM `rv32im-v6-02` 请求 2。端口角色取自 `generate_enter` 的完整记录和端口正文。旧档由适配器显式传入两模式一致的 `observed_order`，保留 `observed_region` 标记。生产构造器要求同请求的 `TCORDER1` 原生下标排列。

| 去重对象 | `a5576a7` 直连 | 本轮直连 | 本轮未闭合首因 |
|---|---:|---:|---|
| kind 80/101 的 265 个相关网 | 93 | 244 | 11 个 tagged，7 个读者，2 个阶段，1 个写者 |
| 请求的 618 个连接网 | 95 | 513 | 39 个 tagged，17 个读者，17 个发布宽度，14 个写者，13 个配置，5 个阶段 |
| 89 条缓冲记录 | 6 | 62 | 按两端网的完整绑定计数 |
| 132 条切片记录 | 62 | 117 | 按两端网的完整绑定计数 |

相关网原有的 132 个读者首因中，125 个转为直连。余下为屏幕 91 的四个网 `1092/1094/1102/1110`、载入端口 54 的两个网 `1667/1671`、写存储端口 56 的网 `1611`。写者首因是时间设备 92 的网 `1022`。阶段首因为晚提交记录 #688/#689，读取 `1038/1120`。整理全请求 692 个动作，656 个动作的本地端口角色已核，36 个动作留待补证。动作盘点与网级闭合分别计数。

## 对照范围

- 固定宽度逻辑、比较与 MUX 使用既有[族证据](../../../native/si/run_templates_coverage.md)和[两模式源码证据](../2026-12-01-si-generation/TC-SI.md)。本次逐条核对 `load`、主槽 `store` 与 run 定义。加法、乘法、解码及混合宽度移位的本地端口动作按固定分派表与完整旧档正文核对。
- Maker、splitter 和 concatenator 逐 pin 核对。配置切片 117 的 pin 1/2 来自生成时形状，运行时读取 pin 0。静态值 90 的 pin 0 发布 U64，pin 1 为形状针。配置针不进入直接值绑定。比较、加法进位、解码及拆分的 U2 物理口上观察到 U1 发布，绑定返回 `PUBLICATION_WIDTH`。
- 开关的使能和数据端是潜在读者，tagged 输出仍要求总线结算。父件输入是无执行期读取的物理端口，父件输出别名校验主描述、宽度和永久 ID 祖先链。kind 51/85 与 kind 84 共用默认分派 `0x140227e30`，其 prototype 地址 `0x1404c7550/0x14050dbe8` 的 `+0x42` 均为零。#78 汇编探针的两段正文均为空，网 990 因此核为只有被动端口。取址沿用[父件证据](../2026-12-01-parent-shared-actions.md)和[分派表](../2026-12-01-si-generation/dispatch.tsv)。
- 带原生下标的合成快照覆盖逆序读、错误阶段、缺端口块、陌生读者、伪别名、多驱动、断开描述、配置缺证及窄发布。两个真实旧档核对 refresh/run 的动作位置和端口正文。RV32IM 的 513 个直连结果逐网核对，网 990 使用两个空探针正文，同时保留旧版归档判据在其他 512 个网的独立对照。

## 复跑

```sh
tc_main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
export TC_TOOLKIT_ROOT="$tc_main"
python -X utf8 -B -m unittest -v tools.test_si_native_port_bindings \
    tools.test_si_port_bindings tools.test_si_archive tools.test_si_emission_order \
    tools.test_circuit_graph_data tools.test_circuit_graph_cli
python -X utf8 -B -m tools.check_si_native_port_bindings \
    "$tc_main/tmp/si-feedback/rv32im-v6-02/request" --out tmp/shared-run/native-roles/recheck
```

报告命令使用新目录，生成 `nets.tsv` 的 618 条首因记录和 `actions.tsv` 的 692 条角色记录。`family_relevant=1` 标出 265 个相关网。Windows 原生尾段写入夹具的复跑见[原生顺序取证](../2026-12-01-emission-order/README.md)。真实原生顺序的新捕获由主程协调。
