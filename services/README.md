# services/

被 **≥2 个产品** 共用的 Python 能力。只依赖 `libs/`。

| 放什么 | 例子 |
|---|---|
| 多个产品都要的封装 | `simctl.py`：仿真控制（热点分析与主频测量都要点运行/停止） |

**不放**：

- 只有一个产品用的东西（放那个产品里）；
- 命令行入口（入口在 `tools/`，这里只提供函数）；
- 库原语（那在 `libs/`）。

判断标准：把它删掉，是不是**两个以上**的产品会坏？只有一个会坏，它就放错了地方。

| 模块 | 是什么 | 被谁用 |
|---|---|---|
| `si_archive.py` | 校验一个 M1 私有归档：身份、摘要、阶段顺序、板匹配、端口完备性 | `circuit_graph`、`hotspot` 后续要读归档时 |
| `circuit_graph.py` | 归档 → `graph.json` v1、图校验、按节点/网/行号的人读查询 | `tools/circuit_graph.py` |
| `circuit_graph_html.py` + `circuit_graph_page.html` | 把同一份图渲成单文件离线 HTML | 同上 |
