# 契约：`graph.json` v1（电路图离线产物）

M2 的字段表。**版本号 1**；未知版本、引用缺失、来源不可复核一律拒绝（见 §5）。文件由
`python tools/circuit_graph.py report` 生成，`inspect` 与 HTML 渲染只读它；不从注释邻近、
重放偏移或同槽多次写推成连接。

## 1. 顶层

```jsonc
{
  "graph_version": 1,
  "request": {
    "archive_dir": "D:/.../tmp/si-feedback/rv32im-v6-02/request",  // 绝对路径，来源绑定
    "board": "rv32im",              // feedback | rv32im，来自 --board 的预期板
    "session_id": "90138df9...", "pid": 56568, "request_index": 2,
    "events": {"begin": 12, "compile_input": 21, ...},   // 阶段 → 原始 seq
    "si_sha256": "...",             // 原始 .si 字节摘要
    "si_bytes": 359683, "si_lines": 10515,
    "canonical_sha256": "efde7584..."  // services.bench_evidence.canonical_source 后的摘要 = 板身份
  },
  "evidence": {"hierarchy": true, "ports": true, "source_lines": true},
  "nodes": [...], "nets": [...], "ports": [...], "edges": [...], "source_lines": {...}
}
```

`evidence` 说明**哪类关系有现场证据**。`ports: false` 时 `nets`／`ports`／`edges` 必须是空数组，
且任何读者都必须显示「未知」，不得显示成「没有连接」。

## 2. `nodes`（节点 = 元件记录下标）

```jsonc
{"index": 90, "kind": 101, "kind_name": "com_static_indexer",
 "permanent_id": "4053713532245795918",   // 十进制字符串；0 也允许，且不唯一 → 不作全局 ID
 "parent": 7,                              // 记录 +0x010 命中的元件下标；无父 = null
 "parent_permanent_id": "3066499806548770345",
 "input_pins": 1, "output_pins": 1}        // 记录 +0x30 / +0x40
```

- `kind_name` 只能取自 `.si` 的元件注释；取不到写 `null`（未知），不猜。
- `parent` 依据 `+0x010 ≠ 0` 且等于某条记录的 `permanent_id`（该 permid 必须唯一命中一条记录）。
  `+0x010 == 0` 只表示「无父」，**不声称是顶层**。

## 3. `ports` / `nets` / `edges`

```jsonc
{"node": 90, "direction": "in", "pin": 0, "net": 1753, "bits": 4, "driver_count": 1, "state": 0}
{"id": 1753, "bits": 4, "drivers": [[88, 0]], "readers": [[90, 0], [91, 0]]}
{"net": 1823, "from": {"node": 90, "direction": "out", "pin": 0},
            "to":   {"node": 92, "direction": "in",  "pin": 0}}
```

`direction` 里 `in` = 端口块 `side=0`（读者），`out` = `side=1`（驱动）。`driver_count` 是端口项
`+0x40` 的原样读数，**语义未证**：它与该网实际驱动数并不总相等（网 2154 记 5、网 1144 记 1 但
有 2 个驱动），所以它只作原始读数展示，不参与任何判据。`edges` 由「每个网的所有驱动 × 所有读者」
展开；多驱动网的互斥性**未证**，不得据此声称某驱动可省。

## 4. `source_lines`（局部源码关联）

```jsonc
"source_lines": {
  "modes": {"refresh": {"start_line": 237, "end_line": 6396},
            "run":     {"start_line": 6397, "end_line": 10515}},
  "components": [
    {"node": 90, "mode": "refresh", "comment_line": 4147, "body_start": 4148, "body_end": 4150,
     "reads":  [{"line": 4148, "nets": [1753]}],
     "writes": [{"line": 4149, "nets": [1823]}, {"line": 4150, "nets": [1824]}],
     "port_lines": [{"line": 4148, "net": 1753, "direction": "in",  "pins": [0]},
                    {"line": 4149, "net": 1823, "direction": "out", "pins": [0]}],
     "unbound": [{"line": 4150, "op": "store", "nets": [1824]}]}
  ]
}
```

- 元件归属由 `.si` 注释 `// <idx> <kind> <bits> <permid>` 决定：`body_start = comment_line + 1`，
  `body_end` = 下一个元件注释的前一行（尾随空行不算），且不越出所属 `mode_*` 函数体。
- `reads` 只认含 `load(` 的行，`writes` 只认含 `store(` 的行；网号取自 `#SIMULATION_STATE + N`。
- `port_lines` **必须**同时满足：行上的网号 ∈ 该元件该方向的端口网，方向与端口方向一致。
  不满足的进 `unbound`，显示为「源码里出现、未关联到端口」，**不反推成连接**。
- 同一元件的 kind 在记录（`rec[0]`）与注释（`// idx <kind>`）不一致 → 拒绝（来源错误）。

## 5. 拒绝条件（CLI 非零，且不写出报告）

1. `graph_version != 1`；缺字段；类型不符。
2. 引用缺失：`edges`／`nets`／`port_lines`／`parent` 指向不存在的节点、端口或网。
3. 来源不可复核：`request.archive_dir` 不存在，或用 M1 v6 校验重算后 `si_sha256`／`session_id`／
   `pid`／`request_index`／`board`／`canonical_sha256` 任一不符（换源、跨请求都落在这里）。
4. 归档本身被 M1 v6 校验拒绝（含端口块缺／重／错——即使同步改了 `bytes`／`sha`）。

## 6. `inspect` 输出（人读文本，非 JSON）

`--node N`：节点身份、父、每个端口 → 网 → 同网其他读者/驱动、两种 mode 下的源码行与绑定；
`--net N`：驱动、读者、位宽，多驱动时标注「互斥性未证」；
`--line N`：该行所属 mode 与元件、该行的读写网、能绑上的端口，绑不上的标「未知」。
