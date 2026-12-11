# services/

被 **≥2 个产品** 共用的 Python 能力。只依赖 `libs/`。

| 放什么 | 例子 |
|---|---|
| 多个产品都要的封装 | `simctl.py`：旧仿真控制；`sdk_session.py`：私有游戏启动、SDK 控制和会话回执；`sim_frequency.py`：游戏主频字段的只读采样 |

**不放**：

- 只有一个产品用的东西（放那个产品里）；
- 命令行入口（入口在 `tools/`，这里只提供函数）；
- 库原语（那在 `libs/`）。

判断标准：把它删掉，是不是**两个以上**的产品会坏？只有一个会坏，它就放错了地方。

| 模块 | 是什么 | 被谁用 |
|---|---|---|
| `si_archive.py` | 校验一个 M1 私有归档：身份、摘要、阶段顺序、板匹配、端口完备性 | `circuit_graph`、`hotspot` 后续要读归档时 |
| `si_native_port_bindings.py` | 从同请求二进制快照绑定已核的本地单驱动网及读者 | kind 80 缓冲与 kind 101 切片的接入适配 |
| `si_port_bindings.py` | 从已验同请求归档绑定 `mode_run` 端口、值驱动、父端别名、收尾、缓存与读者边界 | 两族的独立离线对照 |
| `circuit_graph.py` | 归档 → `graph.json` v1、图校验、按节点/网/行号的人读查询 | `tools/circuit_graph.py` |
| `circuit_graph_html.py` + `circuit_graph_page.html` | 把同一份图渲成单文件离线 HTML | 同上 |

### 原生请求和离线对照

`NativePortBindings(identity=..., preorder_return=..., generate_enter=...)` 接收已校验请求窗口的两个完整事件。
原生下标来自 `preorder_return` 的 `TCORDER1`，`generate_enter` 的全部端口块和摘要必须匹配。生产身份可以留空 `source_sha256`。
旧档可调用 `from_observed_order(..., observed_order=...)`，显式传入完整的观察排列，证据标为 `observed_region`。
`action(index, identity=...)` 返回动作位置、阶段和逐 pin 的本地角色。
`net(id, identity=...)` 返回主描述、驱动、别名、潜在读者和动作位置，或返回带首因及相关端口的 `NativeBindingUnknown`。
`record(index, identity=...)` 要求输入、输出均在已核范围，缓冲的无连接输入允许使用原生哨兵。
调用方还须单独核定投影区外的读者和保留路径的效果。标签为 1 的网需要独立的总线结算证据。
逐网和逐动作复跑见[原生端口角色盘点](../docs/notes/2026-12-01-native-port-roles/README.md)。

`PortBindings(root, board=..., request_index=...)` 读取并校验原始档案。适配器用
`RequestIdentity.from_archive(archive)` 从自己的已验输入形成身份，再调用 `record(index, identity=...)`。
返回值包含输入端、输出网、物理端口和按 SI 行号绑定的读写动作。`ConnectedInput.value_version` 指向直接定义或最后一次守卫贡献的块末尾。`NetBinding.settlement` 另记冲突检查、停机和有效性定义。`net(id, identity=...)` 可单独查询各网的贡献、收尾和边界。`ReaderBoundary.complete` 可随空读者集合返回。
证据不足时查询抛出 `PortBindingRejected`。观察次序取自档案 SI，适配结果仅适用于该请求。
