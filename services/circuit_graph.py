"""从已验身份的 M1 归档构 `graph.json` v1（字段与拒绝口径见
`docs/specs/2026-11-28-circuit-graph-json.md`），并提供查询与人读渲染。

只写现场能证明的关系：

- 层级：元件记录 `+0x010` 命中的元件下标（该永久 ID 必须唯一命中一条记录）。
- 端口与网：`generate_enter` 快照里端口正文的 `(node, side, pin, net)`。
- 源码关联：`.si` 里元件注释行及其后的实际读写行；状态槽与网变量原样记下行上的 id。

没有证据的关系一律显式未知（`evidence.ports = false` 时 `nets`／`ports`／`edges` 为空），
不从注释邻近、重放偏移或同槽多次写推成连接。
"""

import json
import re
import struct
from pathlib import Path

from services import si_archive

GRAPH_VERSION = 1
HEADER_SIZE = si_archive.HEADER.size
STRIDE = si_archive.STRIDE
MODES = ('refresh', 'run')
MAX_INLINE = 12
# `.si` 里元件注释：下标、kind 名、声明位宽、永久 ID。
#
# 尾随部分有四种形态，都必须在场：空、`LATE`（延迟元件）、UI 标签（`load`、`[csr]load`、
# 中文名）、以及它们与空白的组合。早先只认「permid 后仅剩空白」，于是 25 个元件
# （下标 1,2,3,4,5,8,9,10,24,…）在两段里都没有注释行，它们的 body 又被并进前一个元件，
# 使 `--line` 把元件 3 的段报成元件 55。现在允许 permid 之后任意尾随，标签本身不进任何判据。
COMPONENT = re.compile(r'^\s*// (\d+) (com_[a-z0-9_]+) (-?\d+) (?:LATE )?(-?\d+)(?:[ \t].*)?$')
SLOT = re.compile(r'#SIMULATION_STATE \+ (\d+)')
WIRE_VAR = re.compile(r'\bvid(\d+)\b')
# run 段对同一个网变量有两种写：`var vidN = ...` 与 `vidN |= ...`。
# 只认前者会漏掉 67 处写，`--line` 就会把「既读又写」的行报成只读。
# (`var )?vidN <op>=` 里 `<op>` 若是复合赋值（|= &= += …），该行同时**读** N：
# 复合赋值必须先取旧值。9635 的 `vid2154 |= U32 (U32 (value_3))` 就是这样一行。
WIRE_WRITE = re.compile(r'^\s*(?:var )?vid(\d+)\s*(=|\|=|&=|\+=|-=|\^=|<<=|>>=)')
MODE_DEF = re.compile(r'^def mode_(\w+)\(')


class GraphRejected(ValueError):
    """图不足以成立：来源不可复核、版本不符或引用不自洽。"""


# --- 归档 → 图 ---------------------------------------------------------------

def _snapshot(root: Path, index: dict) -> dict:
    seq = index['events']['generate_enter']
    blob = (root / f'e-{seq}.bin').read_bytes()[HEADER_SIZE:]
    size = struct.unpack_from('<Q', blob, 80)[0]
    return {'blob': blob, 'size': size, 'ports_at': 96 + size * STRIDE}


def _records(snapshot: dict) -> list[dict]:
    blob, size = snapshot['blob'], snapshot['size']
    out = []
    for i in range(size):
        base = 96 + i * STRIDE
        out.append({
            'index': i,
            'kind': blob[base],
            'permanent_id': str(struct.unpack_from('<q', blob, base + 8)[0]),
            'parent_permanent_id': str(struct.unpack_from('<q', blob, base + 0x10)[0]),
            'input_pins': struct.unpack_from('<Q', blob, base + 0x30)[0],
            'output_pins': struct.unpack_from('<Q', blob, base + 0x40)[0],
        })
    return out


def _port_blocks(snapshot: dict) -> dict[tuple[int, int], list[dict]]:
    """(元件下标, side) → 端口项。side=0 是输入（读者），side=1 是输出（驱动）。

    两个字段的取法都来自交叉验证，不是猜：

    - **位宽 = `+0x38`**。用 `.si` 里各网实际的载入/存储宽度（`load(<U32>, #SIMULATION_STATE + N)`、
      `store(+N, U1 (...))`）比对所有**有读者**的网：0 处不符（588 个可比的网里）。带读者的网上
      `+0x38` 还与同网所有端口项恒等。**不要在无读者网上拿它当定论**：68 个无读者网里有 63 个
      能比对，17 个 `+0x38` 比 `.si` 宽 1 位（`.si` 都写 U1、`+0x38` 记 2，全是按位切分的单输出）。
      M2 只读拓扑，这些网没有下游读者，位宽不参与任何判断，照原样输出即可。
    - `+0x10` 不是位宽（拿它比 `.si` 有 325 处不符）。

    端口项自带的 `+0x40` 只作原始读数保留：它不与实际驱动数一致（网 2154 记 5、
    网 1144 记 1 却有 2 个驱动），语义未证，不参与任何判据。
    """
    blob, offset, end = snapshot['blob'], snapshot['ports_at'], len(snapshot['blob'])
    blocks: dict[tuple[int, int], list[dict]] = {}
    while offset + 12 <= end:
        node, side, state, length = struct.unpack_from('<IBBH', blob, offset)
        offset += 12
        items = []
        if not state:
            for pin in range(length):
                item = blob[offset + pin * 0x50: offset + (pin + 1) * 0x50]
                items.append({
                    'node': node,
                    'direction': 'in' if side == 0 else 'out',
                    'pin': pin,
                    'net': struct.unpack_from('<Q', item, 8)[0],
                    'bits': struct.unpack_from('<Q', item, 0x38)[0],
                    'driver_count': struct.unpack_from('<H', item, 0x40)[0],
                    'state': state,
                })
            offset += length * 0x50
        blocks[(node, side)] = items
    return blocks


def _source_lines(source: bytes) -> list[str]:
    # `.si` 是 UTF-8（RV32IM 档有 240 个非 ASCII 字节），用默认编码会炸。
    # 末尾还有 3 行 CRLF 空行；按 \n 切出的第 N 项就是第 N 行（1-based）。
    return [line.rstrip(b'\r').decode('utf-8', errors='replace')
            for line in source.split(b'\n')]


def _mode_bounds(lines: list[str]) -> dict[str, dict]:
    bounds = {}
    for i, line in enumerate(lines):
        match = MODE_DEF.match(line)
        if match is None or match[1] not in MODES:
            continue
        end = next((j + 1 for j in range(i + 1, len(lines)) if lines[j].startswith('}')), None)
        if end is None:
            raise GraphRejected(f'.si 的 mode_{match[1]} 没有结束括号')
        bounds[match[1]] = {'start_line': i + 1, 'end_line': end}
    missing = set(MODES) - bounds.keys()
    if missing:
        raise GraphRejected(f'.si 缺函数：{", ".join(sorted(missing))}')
    return bounds


def _comments(lines: list[str], mode: dict) -> list[tuple[int, str, int]]:
    """返回 [(元件下标, kind 名, 注释行号)]，按出现顺序；同一下标不得出现两种 kind。"""
    found: dict[int, tuple[str, int]] = {}
    order = []
    for line_no in range(mode['start_line'], mode['end_line'] + 1):
        match = COMPONENT.match(lines[line_no - 1])
        if match is None:
            continue
        index = int(match[1])
        if index in found and found[index][0] != match[2]:
            raise GraphRejected(f'.si 第 {line_no} 行把元件 {index} 的 kind 写成 {match[2]}，'
                                f'与第 {found[index][1]} 行的 {found[index][0]} 不符')
        if index not in found:
            order.append(index)
        found.setdefault(index, (match[2], line_no))
    return [(index, found[index][0], found[index][1]) for index in order]


def _line_roles(line: str) -> tuple[list[int], list[int]]:
    """一行里被写和被读的 id，分开返回。

    两种 mode 的写法不同，且同一行可以兼有读写：

    - `refresh` 体用状态槽 `#SIMULATION_STATE + N`。`store(...)` 的第一处槽是被写目标，
      同行其余槽是被读源（`store(+1823, U1 (load(+1753)))` 写 1823、读 1753）。
    - `run` 体既有状态槽行（跨拍状态），也有网变量 `vid<N>`。赋值目标 `vid<N>` 是被写，
      同行其他 `vid<M>` 是被读 —— 9030 行 `var vid1823 = ... vid1753 ...` 同时写 1823、读 1753。
      复合赋值（`vidN |= ...`）还要读旧值，所以那一行的目标网同时出现在读与写里。
      不这样分就会把 run 段整体记成写、读为空，`--line` 与 HTML 都会缺一半。
    """
    writes: list[int] = []
    reads: list[int] = []
    if '#SIMULATION_STATE' in line:
        nets = [int(n) for n in SLOT.findall(line)]
        if not nets:
            return writes, reads
        if 'store(' in line:
            writes.append(nets[0])
            reads.extend(n for n in nets[1:] if n not in reads)
        else:
            reads.extend(n for n in nets if n not in reads)
        return writes, reads
    target = WIRE_WRITE.match(line)
    target_net = int(target[1]) if target else None
    compound = bool(target) and target[2] != '='
    for net in (int(n) for n in WIRE_VAR.findall(line)):
        if net == target_net:
            writes.append(net)
            # 复合赋值要读旧值，所以这一行对同一个网既读又写。
            if compound and net not in reads:
                reads.append(net)
        elif net not in reads:
            reads.append(net)
    return writes, reads


def _source_components(lines, modes, kinds, ports_by_node) -> list[dict]:
    out = []
    for name in MODES:
        mode = modes[name]
        order = kinds[name]
        for position, (index, kind_name, comment_line) in enumerate(order):
            following = (order[position + 1][2] if position + 1 < len(order)
                         else mode['end_line'] + 1)
            body_end = following - 1
            # 元件体尾部是排版空行，不算进范围。
            while body_end > comment_line and not lines[body_end - 1].strip():
                body_end -= 1
            entry = {
                'node': index, 'mode': name, 'kind_name': kind_name,
                'comment_line': comment_line,
                'body_start': min(comment_line + 1, body_end),
                'body_end': max(body_end, comment_line),
                'comment_text': lines[comment_line - 1],
                'reads': [], 'writes': [], 'port_lines': [], 'unbound': [],
            }
            ports = ports_by_node.get(index, [])
            for line_no in range(comment_line + 1, entry['body_end'] + 1):
                text = lines[line_no - 1]
                writes, reads = _line_roles(text)
                for role, nets in (('read', reads), ('write', writes)):
                    if not nets:
                        continue
                    direction = 'in' if role == 'read' else 'out'
                    entry['reads' if role == 'read' else 'writes'].append(
                        {'line': line_no, 'nets': nets, 'text': text})
                    bound = 0
                    for net in nets:
                        pins = [p['pin'] for p in ports
                                if p['net'] == net and p['direction'] == direction]
                        if pins:
                            bound += 1
                            entry['port_lines'].append({'line': line_no, 'net': net,
                                                        'direction': direction, 'pins': pins})
                    # 没有端口证据时不能记 unbound —— 那是「未知」，不是「源码里出现但没连上」。
                    if ports and bound != len(nets):
                        entry['unbound'].append({'line': line_no, 'op': role, 'nets': nets,
                                                 'text': text})
            out.append(entry)
    return out


def _hierarchy(records: list[dict]) -> None:
    """按 `+0x010` 指到的永久 ID 定父；该 ID 必须唯一命中一条记录，否则记未知并不猜。"""
    owners: dict[str, list[int]] = {}
    for record in records:
        if record['permanent_id'] != '0':
            owners.setdefault(record['permanent_id'], []).append(record['index'])
    for record in records:
        target = record.pop('parent_permanent_id')
        record['parent'] = None
        record['parent_permanent_id'] = None
        if target == '0':
            continue
        hits = owners.get(target, [])
        if len(hits) == 1:
            record['parent'] = hits[0]
            record['parent_permanent_id'] = target
        else:
            # 指不到唯一元件：这是「未知」，不是「无父」。
            record['parent_ambiguous_permanent_id'] = target


def _nets_and_edges(ports: list[dict]) -> tuple[list[dict], list[dict]]:
    grouped: dict[int, dict] = {}
    for port in ports:
        entry = grouped.setdefault(port['net'], {'id': port['net'],
                                                 'bits': port['bits'],
                                                 'drivers': [], 'readers': []})
        entry['drivers' if port['direction'] == 'out' else 'readers'].append(
            [port['node'], port['pin']])
    nets = [grouped[key] for key in sorted(grouped)]
    edges = []
    for net in nets:
        for driver in net['drivers']:
            for reader in net['readers']:
                edges.append({'net': net['id'],
                              'from': {'node': driver[0], 'direction': 'out', 'pin': driver[1]},
                              'to': {'node': reader[0], 'direction': 'in', 'pin': reader[1]}})
    return nets, edges


def parse_archive(root: Path, board: str = 'feedback') -> dict:
    """校验归档并构图。拒绝条件见契约 §5；这里不写任何文件。"""
    root = Path(root)
    # 先按无端口区做一次常规校验，再按字节布局判断是否该要求端口完备性：
    # 「没有端口区」= 未知（小反馈板就没采），「有端口区但缺块」= 证据不完整（拒绝）。
    try:
        index = si_archive.check(root, board, require_topology=False)
        include_ports = si_archive.has_port_body(root, index)
        if include_ports:
            index = si_archive.check(root, board, require_topology=True)
    except si_archive.Rejected as error:
        raise GraphRejected(str(error)) from error

    source = (root / 'request.si').read_bytes()
    lines = _source_lines(source)
    snapshot = _snapshot(root, index)
    records = _records(snapshot)
    _hierarchy(records)

    blocks = _port_blocks(snapshot) if include_ports else {}
    ports = [item for _, items in sorted(blocks.items()) for item in items]
    ports_by_node: dict[int, list[dict]] = {}
    for port in ports:
        ports_by_node.setdefault(port['node'], []).append(port)

    modes = _mode_bounds(lines)
    kinds = {}
    for name in MODES:
        kinds[name] = _comments(lines, modes[name])
        for index_in, kind_name, comment_line in kinds[name]:
            if index_in >= len(records):
                raise GraphRejected(f'.si 第 {comment_line} 行引用越界的元件下标 {index_in}')
            match = COMPONENT.match(lines[comment_line - 1])
            if records[index_in]['permanent_id'] != str(int(match[4])):
                raise GraphRejected(f'元件 {index_in} 的永久 ID 在记录里是 '
                                    f'{records[index_in]["permanent_id"]}，注释写 {match[4]}')

    names = {}
    for name in MODES:
        names.update({index_in: kind_name for index_in, kind_name, _ in kinds[name]})
    for record in records:
        record['kind_name'] = names.get(record['index'])

    nets, edges = _nets_and_edges(ports)
    graph = {
        'graph_version': GRAPH_VERSION,
        'request': {
            'archive_dir': root.resolve().as_posix(),
            'board': board,
            'session_id': index['session_id'],
            'pid': index['pid'],
            'request_index': index['request_index'],
            'events': index['events'],
            'si_sha256': index['source_sha256'],
            'si_bytes': len(source),
            'si_lines': len(lines) - 1 if lines and lines[-1] == '' else len(lines),
            'canonical_sha256': si_archive.BOARDS[board],
        },
        'evidence': {'hierarchy': True, 'ports': include_ports,
                     'source_lines': bool(kinds['refresh'] or kinds['run'])},
        'nodes': records,
        'nets': nets,
        'ports': ports,
        'edges': edges,
        'source_lines': {'modes': modes,
                         'components': _source_components(lines, modes, kinds, ports_by_node)},
    }
    validate_graph(graph)
    return graph


# --- 读图与校验 --------------------------------------------------------------

def load_graph(path: Path) -> dict:
    try:
        return json.loads(Path(path).read_text(encoding='utf-8'))
    except OSError as error:
        raise GraphRejected(f'读不到图文件：{error}') from error
    except json.JSONDecodeError as error:
        raise GraphRejected(f'图文件不是合法 JSON：{error}') from error


def _require(condition, message):
    if not condition:
        raise GraphRejected(message)


def validate_graph(graph: dict, si_source: bytes | None = None) -> None:
    """校验 v1 字段、引用自洽与（可选的）源码行原文一致。"""
    _require(isinstance(graph, dict), '图不是 JSON 对象')
    _require(graph.get('graph_version') == GRAPH_VERSION,
             f'图版本 {graph.get("graph_version")!r} 不是 {GRAPH_VERSION}')
    for key in ('request', 'evidence', 'nodes', 'nets', 'ports', 'edges', 'source_lines'):
        _require(key in graph, f'图缺字段 {key}')
    request = graph['request']
    for key in ('archive_dir', 'board', 'session_id', 'pid', 'request_index', 'events',
                'si_sha256', 'si_bytes', 'si_lines', 'canonical_sha256'):
        _require(key in request, f'图缺 request.{key}')
    _require(request['board'] in si_archive.BOARDS,
             f'图记录的板 {request["board"]!r} 不认识')
    evidence = graph['evidence']
    for key in ('hierarchy', 'ports', 'source_lines'):
        _require(isinstance(evidence.get(key), bool), f'evidence.{key} 不是布尔')

    nodes = {node['index']: node for node in graph['nodes']}
    _require(len(nodes) == len(graph['nodes']), '节点 index 重复')
    for node in graph['nodes']:
        for key in ('index', 'kind', 'kind_name', 'permanent_id', 'parent',
                    'parent_permanent_id', 'input_pins', 'output_pins'):
            _require(key in node, f'节点 {node.get("index")} 缺字段 {key}')
        _require(isinstance(node['permanent_id'], str),
                 f'节点 {node["index"]} 的 permanent_id 必须是十进制字符串')
        _require(int(node['permanent_id']) == int(node['permanent_id']),
                 f'节点 {node["index"]} 的 permanent_id 不是十进制整数')
        if node['parent'] is not None:
            _require(node['parent'] in nodes,
                     f'节点 {node["index"]} 的父 {node["parent"]} 不在图里')

    nets = {net['id']: net for net in graph['nets']}
    _require(len(nets) == len(graph['nets']), '网 id 重复')
    for net in graph['nets']:
        for key in ('id', 'bits', 'drivers', 'readers'):
            _require(key in net, f'网 {net.get("id")} 缺字段 {key}')
        for side in ('drivers', 'readers'):
            for pair in net[side]:
                _require(len(pair) == 2, f'网 {net["id"]} 的 {side} 项不是 [node, pin]')
                _require(pair[0] in nodes,
                         f'网 {net["id"]} 的 {side} 引用不存在的节点 {pair[0]}')

    ports = graph['ports']
    direction_of = {}
    for port in ports:
        for key in ('node', 'direction', 'pin', 'net', 'bits', 'driver_count', 'state'):
            _require(key in port, f'端口项缺字段 {key}')
        _require(port['node'] in nodes, f'端口项引用不存在的节点 {port["node"]}')
        _require(port['direction'] in ('in', 'out'),
                 f'端口方向只能是 in/out，实为 {port["direction"]!r}')
        _require(port['net'] in nets, f'端口项引用不存在的网 {port["net"]}')
        direction_of[(port['node'], port['direction'], port['net'])] = port['pin']

    if not evidence['ports']:
        for key in ('nets', 'ports', 'edges'):
            _require(not graph[key], f'evidence.ports 为 false，但 {key} 非空')

    pairs = {(edge['from']['node'], edge['from']['pin'], edge['to']['node'], edge['to']['pin'],
              edge['net']) for edge in graph['edges']}
    _require(len(pairs) == len(graph['edges']), '边重复')
    expected = set()
    for net in graph['nets']:
        for driver in net['drivers']:
            for reader in net['readers']:
                expected.add((driver[0], driver[1], reader[0], reader[1], net['id']))
    _require(pairs == expected,
             '边与网不自洽：' + ('少了 ' + repr(sorted(expected - pairs)[:3]) if expected - pairs
                                 else '多了 ' + repr(sorted(pairs - expected)[:3])))
    for edge in graph['edges']:
        _require(edge['from']['node'] in nodes and edge['to']['node'] in nodes,
                 '边引用不存在的节点')

    modes = graph['source_lines']['modes']
    for name in MODES:
        _require(name in modes, f'source_lines.modes 缺 {name}')
        _require(modes[name]['start_line'] <= modes[name]['end_line'],
                 f'mode {name} 的行范围倒置')
    lines = _source_lines(si_source) if si_source is not None else None
    for entry in graph['source_lines']['components']:
        _require(entry['node'] in nodes, f'源码记录引用不存在的节点 {entry["node"]}')
        _require(entry['mode'] in MODES, f'源码记录的 mode {entry["mode"]!r} 不认识')
        _require(not (entry['port_lines'] and not evidence['ports']),
                 f'元件 {entry["node"]} 在无端口证据时仍有 port_lines')
        for record in entry['reads'] + entry['writes']:
            _require('text' in record, f'元件 {entry["node"]} 第 {record.get("line")} 行缺 text')
            if lines is not None:
                line_no = record['line']
                _require(1 <= line_no <= len(lines),
                         f'源码行 {line_no} 越界（共 {len(lines)} 行）')
                _require(lines[line_no - 1] == record['text'],
                         f'源码行 {line_no} 的 text 与该行原文不符')
        for record in entry['port_lines']:
            key = (entry['node'], record['direction'], record['net'])
            _require(key in direction_of,
                     f'元件 {entry["node"]} 第 {record["line"]} 行声称绑定 '
                     f'{record["direction"]} 网 {record["net"]}，但该方向没有这个端口')
            _require(record['pins'] == [direction_of[key]]
                     or direction_of[key] in record['pins'],
                     f'元件 {entry["node"]} 第 {record["line"]} 行的 pin 与端口项不符')


# --- 人读渲染 ----------------------------------------------------------------

def _pin_text(pairs: list) -> str:
    shown = [f'{node}(pin{pin})' for node, pin in pairs[:MAX_INLINE]]
    if len(pairs) > MAX_INLINE:
        shown.append(f'…共 {len(pairs)} 个')
    return ', '.join(shown)


def _node_ports(graph: dict, index: int, direction: str) -> list[dict]:
    return [port for port in graph['ports']
            if port['node'] == index and port['direction'] == direction]


def _mates(graph: dict, net_id: int, skip: tuple | None) -> tuple[list, list]:
    """该网的驱动与读者；`skip=(node, direction, pin)` 用于去掉「自己的这一个端口」。"""
    net = next((item for item in graph['nets'] if item['id'] == net_id), None)
    if net is None:
        return [], []
    def keep(pair, direction):
        return not (skip and skip[0] == pair[0] and skip[1] == direction and skip[2] == pair[1])
    return ([pair for pair in net['drivers'] if keep(pair, 'out')],
            [pair for pair in net['readers'] if keep(pair, 'in')])


def describe_node(graph: dict, index: int) -> str:
    node = next((item for item in graph['nodes'] if item['index'] == index), None)
    if node is None:
        raise GraphRejected(f'该归档没有下标为 {index} 的元件')
    kind = node['kind_name'] or f'kind {node["kind"]}'
    out = [f'元件 {index} {kind} 永久 ID {node["permanent_id"]}']
    if node['parent'] is None:
        out.append(f'父 无父'
                   + (f'（记录里的父永久 ID {node["parent_ambiguous_permanent_id"]} '
                      f'指不到唯一元件）' if 'parent_ambiguous_permanent_id' in node else ''))
    else:
        out.append(f'父 {node["parent"]} 永久 ID {node["parent_permanent_id"]}')
    kids = [item['index'] for item in graph['nodes'] if item['parent'] == index]
    if kids:
        listed = ', '.join(str(kid) for kid in kids[:MAX_INLINE])
        if len(kids) > MAX_INLINE:
            listed += f', …共 {len(kids)} 个'
        out.append('子元件 ' + listed)
    for direction in ('in', 'out'):
        ports = _node_ports(graph, index, direction)
        label = '入' if direction == 'in' else '出'
        if not graph['evidence']['ports']:
            out.append(f'{label} 未知：该归档没有端口正文，不能当作没有连接')
            continue
        if not ports:
            out.append(f'{label} 该方向没有端口')
            continue
        for port in ports:
            drivers, readers = _mates(graph, port['net'], (index, direction, port['pin']))
            parts = []
            if drivers:
                parts.append('驱动 ' + _pin_text(drivers))
            if readers:
                parts.append('读者 ' + _pin_text(readers))
            detail = '；'.join(parts) if parts else '没有其他端口连到该网'
            out.append(f'{label} pin{port["pin"]} → 网 {port["net"]}'
                       f'（{port["bits"]} 位，{detail}）')
    seen_modes = set()
    for entry in graph['source_lines']['components']:
        if entry['node'] != index or entry['mode'] in seen_modes:
            continue
        seen_modes.add(entry['mode'])
        out.append(f'{entry["mode"]} 注释行 {entry["comment_line"]}，'
                   f'主体 {entry["body_start"]}–{entry["body_end"]}')
        for record in entry['reads']:
            out.append(f'  {record["line"]} 读 网 {", ".join(map(str, record["nets"]))}：'
                       f'{record["text"].strip()}')
        for record in entry['writes']:
            out.append(f'  {record["line"]} 写 网 {", ".join(map(str, record["nets"]))}：'
                       f'{record["text"].strip()}')
        for record in entry['unbound']:
            out.append(f'  {record["line"]} 未绑定端口 网 '
                       f'{", ".join(map(str, record["nets"]))}：{record["text"].strip()}')
    if not seen_modes:
        out.append('未知：该元件在两段源码里都没有可绑定的注释行')
    return '\n'.join(out)


def describe_net(graph: dict, net_id: int) -> str:
    net = next((item for item in graph['nets'] if item['id'] == net_id), None)
    if not graph['evidence']['ports'] or net is None:
        raise GraphRejected(f'未知：该归档没有网 {net_id} 的端口证据')
    out = [f'网 {net_id} {net["bits"]} 位',
           f'驱动 {len(net["drivers"])}：{_pin_text(net["drivers"])}',
           f'读者 {len(net["readers"])}：{_pin_text(net["readers"])}']
    if len(net['drivers']) > 1:
        out.append('多驱动：互斥性未证，不能据此声称任一驱动可省')
    marks = sorted({port['driver_count'] for port in graph['ports']
                    if port['net'] == net_id})
    if marks:
        out.append(f'端口项的驱动标记 {"/".join(map(str, marks))}（语义未证，仅原始读数）')
    return '\n'.join(out)


def describe_line(graph: dict, line_no: int) -> str:
    modes = graph['source_lines']['modes']
    mode = next((name for name in MODES
                 if modes[name]['start_line'] <= line_no <= modes[name]['end_line']), None)
    head = f'行 {line_no}' + (f' {mode}' if mode else '')
    owners = []
    for entry in graph['source_lines']['components']:
        if entry['comment_line'] == line_no:
            owners.append((entry, None))
            continue
        for record in entry['reads']:
            if record['line'] == line_no:
                owners.append((entry, ('读', record)))
        for record in entry['writes']:
            if record['line'] == line_no:
                owners.append((entry, ('写', record)))
    if not owners:
        return head + '\n未知：该行没有绑定到元件的读写'
    out = [head]
    for entry, bound in owners:
        if bound is None:
            out.append(f'元件 {entry["node"]} {entry["mode"]} 的注释头，'
                       f'主体 {entry["body_start"]}–{entry["body_end"]}')
            out.append(entry['comment_text'].strip())
            continue
        role, record = bound
        out.append(f'元件 {entry["node"]} {entry["mode"]} {role}')
        out.append(f'{line_no}│ {record["text"].strip()}')
        for net_id in record['nets']:
            verdict = []
            if graph['evidence']['ports']:
                drivers, readers = _mates(graph, net_id, None)
                verdict.append(f'{len(drivers)} 驱动 / {len(readers)} 读者')
            else:
                verdict.append('未知：该归档没有端口正文')
            out.append(f'网 {net_id}：' + '，'.join(verdict))
    return '\n'.join(out)
