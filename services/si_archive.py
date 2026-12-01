"""校验一个 M1 私有归档是不是完整、未改、且属于预期板的单请求。

唯一实现：逻辑来自 `tmp/si-generation/archive_stream_v6.py`（M1 的实证校验器），
搬进 `services/` 是为了让 M2 的读图工具不再把 `tmp/` 当运行依赖。
旧索引和端口行为见 `tools/test_circuit_graph_data.py`，离线 run 导出见 `tools/test_si_archive.py`。

判据要点（每一条都来自现场字节，不是推断）：

- 事件流：`seq` 严格递增；`begin`/`end` 划出请求窗口，窗口不得重叠、请求号不得重复；
  同一窗口内阶段必须严格按 `PHASES` 递增。任一条不满足即拒绝。
- 原始载荷：`sha` 与 `bytes` 必须与磁盘上的 `e-N.bin` 相符，且载荷自带的归属头
  （会话/PID/请求/TID/seq/阶段）必须与事件行相同 —— 换了文件或挪了阶段都会露馅。
- 板身份：`generate_return` 或 `compile_input` 经 `canonical_source` 归一化后的摘要
  必须等于预期板；两个阶段都必须有，且目标请求必须唯一。
- `preorder` 第 8 参输出的 `+0x80` 头的 `len` 必须同时等于生成端头的 `len` 与生成端
  实际记录条数 —— 这是 M1 证明的绑定关系，不是看地址。
- 发射增量必须落在对应 `mode_*` 函数的函数体内，且能追到一条 preorder 元件记录。
- 端口正文（`require_ports`）：每条元件记录必须恰有输入、输出各一个块，块里的 `length`
  必须等于记录 `+0x30`/`+0x40` 的头，下标不得越界、不得重复、尾部不得有多余字节。
"""

import hashlib
import json
import re
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Literal

from services.bench_evidence import canonical_source

FILE_LIMIT = 8 * 1024 * 1024
SESSION_LIMIT = 64 * 1024 * 1024
LOG_LIMIT = 128 * 1024
STRIDE = 0x238
HEADER = struct.Struct('<8s6Q')
PREORDER_OUT_AT = 24
PREORDER_RECORDS_AT = PREORDER_OUT_AT + 0xC0
PREORDER_ORDER_TAG = b'TCORDER1'
PREORDER_INDEX = struct.Struct('<q')
EXE_SHA = '8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21'
COMPILER_SHA = '95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec'
# 目标板的规范化源码摘要。小板与 RV32IM 各一个；用 board 选择，缺省仍是小板，
# 这样「错板」依然被拒（拿小板摘要去验 RV32IM 归档，或反之，candidates 为空 → reject）。
BOARDS = {
    'feedback': 'f6056cc5ba350a051f522e0bca1cee97790a4b6555d2a45a629df2fd5ecfa810',
    'rv32im': 'efde7584d1a2e62ddca6cf606ae067037190daa01b0654381fd2e61982d75cef',
}
PHASES = (
    'begin', 'preorder_enter', 'preorder_return', 'generate_enter',
    'emit_refresh_before', 'emit_refresh_after', 'emit_run_before', 'emit_run_after',
    'generate_return', 'compile_input', 'end',
)
# 按 PHASES 顺序对逐事件摘要（每行一个、含尾换行）取 SHA-256。
# Counter 的简版索引未绑定发射边界，单凭现场流自身的摘要无法拒绝连同日志一起改写的快照。
_RUN_WINDOWS = {
    'counter': (4, '136fff5be3a3a18d66df47e33c9640805507abde45921c03f459dca2abe2af08'),
    'rv32im': (2, '69c2f360e5005590e0f7da6d43884c2c16d96119ccf705d29c9d1580ad093987'),
}
EVENT = re.compile(
    rb'seq=([0-9]{1,20}) phase=([a-z_]+) session=([-\w]{1,63}) '
    rb'pid=([0-9]{1,10}) request=([0-9]{1,10}) tid=([0-9]{1,10}) '
    rb'bytes=([0-9]{1,8}) sha=([a-f0-9]{64}) file=(e-[0-9]{1,20}\.bin)'
)
COMPONENT_OP = re.compile(
    rb'^[ \t]*// ([0-9]+) (com_[a-z0-9_]+) [0-9]+(?: LATE)? (-?[0-9]+)[ \t]*\r?\n'
    rb'([ \t]*[^/\s][^\r\n]*)', re.MULTILINE,
)


class Rejected(ValueError):
    """The evidence cannot establish a complete request."""


@dataclass(frozen=True)
class Event:
    seq: int
    phase: str
    session: str
    pid: int
    request: int
    tid: int
    size: int
    sha: str
    name: str

    @classmethod
    def parse(cls, line: bytes, number: int):
        match = EVENT.fullmatch(line)
        if match is None:
            raise Rejected(f'原始事件第 {number} 行格式不符')
        seq, phase, session, pid, request, tid, size, sha, name = match.groups()
        result = cls(int(seq), phase.decode(), session.decode(), int(pid), int(request),
                     int(tid), int(size), sha.decode(), name.decode())
        if result.phase not in PHASES or result.name != f'e-{result.seq}.bin':
            raise Rejected(f'原始事件第 {number} 行阶段或文件名不符')
        if not HEADER.size <= result.size <= FILE_LIMIT or not all(
                (result.seq, result.pid, result.request, result.tid)):
            raise Rejected(f'原始事件第 {number} 行长度或身份无效')
        return result


@dataclass(frozen=True)
class RunPort:
    record_index: int
    direction: Literal['in', 'out']
    pin: int
    net: int
    bits: int


@dataclass(frozen=True)
class RunArchive:
    """同请求离线证据。

    run_span 是 source 中 run 发射增量的半开字节区间，refresh_span 同理。
    events 是请求内按阶段顺序排列的 (阶段, 事件序号)。
    records 按生成表下标排列，每项为原始记录。
    preorder_index_count 仅来自序列头，数组元素未保存。
    """

    board: str
    exe_sha256: str
    compiler_sha256: str
    session_id: str
    pid: int
    request_index: int
    source_sha256: str
    generate_sha256: str
    source: bytes
    events: tuple[tuple[str, int], ...]
    refresh_span: tuple[int, int]
    run_span: tuple[int, int]
    records: tuple[bytes, ...]
    ports: tuple[RunPort, ...]
    preorder_index_count: int
    preorder_indices_saved: Literal[False] = False


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read_file(path: Path, limit: int) -> bytes:
    if path.is_symlink() or not path.is_file():
        raise Rejected(f'缺原始文件或路径不是普通文件：{path.name}')
    with path.open('rb') as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise Rejected(f'原始文件超上限：{path.name}')
    return data


def validate_stream(root: Path, capture: dict):
    if (root / 'invalid.txt').exists():
        raise Rejected('探针标为无效会话')
    if capture.get('exe_sha256') != EXE_SHA or capture.get('compiler_sha256') != COMPILER_SHA:
        raise Rejected('启动收据的构建指纹不符')
    log = read_file(root / 'events.log', LOG_LIMIT)
    if not log.endswith(b'\n'):
        raise Rejected('原始流为空或尾行不完整')
    events = [Event.parse(line, number) for number, line in enumerate(log.splitlines(), 1)]
    if sum(event.size for event in events) > SESSION_LIMIT:
        raise Rejected('会话原始数据超上限')
    active = None
    previous = 0
    seen = set()
    windows = {}
    for event in events:
        if event.seq <= previous:
            raise Rejected('原始 seq 不严格递增')
        previous = event.seq
        if event.session != capture.get('session_id') or event.pid != capture.get('pid'):
            raise Rejected('原始事件归属不符：会话/PID')
        if event.phase == 'begin':
            if active is not None:
                raise Rejected('原始请求窗口重叠')
            if event.request in seen:
                raise Rejected('原始请求编号重复')
            seen.add(event.request)
            active = (event.request, event.tid)
            windows[event.request] = {}
        if active != (event.request, event.tid):
            raise Rejected('原始事件归属不符：活动请求/TID')
        window = windows[event.request]
        if window and PHASES.index(event.phase) <= PHASES.index(next(reversed(window))):
            raise Rejected('原始请求内阶段重复或乱序')
        window[event.phase] = event
        if event.phase == 'end':
            active = None
    if active is not None:
        raise Rejected('原始请求没有 end')

    payloads = {}
    for event in events:
        blob = read_file(root / event.name, event.size)
        if len(blob) != event.size or sha(blob) != event.sha:
            raise Rejected(f'{event.phase} 的原始长度或摘要不符')
        session = int.from_bytes(hashlib.sha256(event.session.encode()).digest()[:8], 'little')
        header = (b'TCSTRM04', session, event.pid, event.request, event.tid,
                  event.seq, PHASES.index(event.phase))
        if HEADER.unpack_from(blob) != header:
            raise Rejected(f'{event.phase} 原始二进制归属头不符')
        if event.phase in ('begin', 'end') and len(blob) != HEADER.size:
            raise Rejected(f'{event.phase} 原始载荷不应含正文')
        payloads[event.seq] = blob
    return log, windows, payloads


def records_from(data: bytes, start: int, count: int, what: str):
    end = start + count * STRIDE
    if end > len(data):
        raise Rejected(f'{what} 元件记录不完整')
    records = [data[pos:pos + STRIDE] for pos in range(start, end, STRIDE)]
    return records, end


def parse_preorder_order(preorder: bytes, *, record_count: int) -> tuple[int, ...]:
    """Read the native index array from a preorder_return event body."""
    if len(preorder) < PREORDER_RECORDS_AT:
        raise Rejected('preorder_return 快照结构不完整')
    order_count, order_pointer = struct.unpack_from('<QQ', preorder, PREORDER_OUT_AT)
    table_count, table_pointer = struct.unpack_from('<QQ', preorder, PREORDER_OUT_AT + 0x80)
    if order_count != table_count or table_count != record_count:
        raise Rejected('preorder 下标数与元件表记录数不符')
    if order_count and (not order_pointer or not table_pointer):
        raise Rejected('preorder 下标或元件序列指针为空')
    table_end = PREORDER_RECORDS_AT + table_count * STRIDE
    if len(preorder) < table_end:
        raise Rejected('preorder 元件记录不完整')
    tail = preorder[table_end:]
    if not tail:
        raise Rejected('preorder_return 缺下标正文')
    if not tail.startswith(PREORDER_ORDER_TAG):
        raise Rejected('preorder_return 下标正文标记不符')
    payload = tail[len(PREORDER_ORDER_TAG):]
    if len(payload) != order_count * PREORDER_INDEX.size:
        raise Rejected('preorder 下标正文长度不符')
    indices = tuple(index for (index,) in PREORDER_INDEX.iter_unpack(payload))
    if any(index < 0 or index >= record_count for index in indices):
        raise Rejected('preorder 元件下标越界')
    if len(set(indices)) != record_count:
        raise Rejected('preorder 元件下标重复')
    return indices


def component(record: bytes):
    return record[0], struct.unpack_from('<q', record, 8)[0]


def mode_bounds(source: bytes, role: str):
    match = re.search(rb'^def mode_' + role.encode() + rb'\([^\r\n]*\) None \{\r?\n',
                      source, re.MULTILINE)
    if match is None:
        raise Rejected(f'.si 无 {role} 函数')
    end = re.search(rb'^}\r?$', source[match.end():], re.MULTILINE)
    if end is None:
        raise Rejected(f'.si 无 {role} 结束括号')
    return match.end(), match.end() + end.start()


def emitter_span(source: bytes, role: str, before: bytes, after: bytes, known: set):
    if len(before) < 24:
        raise Rejected(f'{role} 发射前没有序列头')
    caller, count, pointer = struct.unpack_from('<3Q', before)
    if caller != {'refresh': 0x25C0AE, 'run': 0x25C1B9}[role]:
        raise Rejected(f'{role} 调用点归属不符')
    if not count or not pointer:
        raise Rejected(f'{role} 元件序列为空')
    records, end = records_from(before, 24, count, role)
    prefix = before[end:]
    if len(after) <= len(prefix):
        raise Rejected(f'{role} 发射增量为空')
    if not after.startswith(prefix):
        raise Rejected(f'{role} 发射修改了已有前缀')
    start, stop = mode_bounds(source, role)
    if not start <= len(prefix) < len(after) <= stop or not source.startswith(after):
        raise Rejected(f'{role} 发射增量不在原始 .si 对应函数体')
    delta = after[len(prefix):]
    for entry in COMPONENT_OP.finditer(delta):
        index, permanent_id = int(entry[1]), int(entry[3])
        if index < len(records) and permanent_id:
            key = component(records[index])
            if key[1] != permanent_id or key not in known:
                continue
            return {
                'bytes': [len(prefix), len(after)],
                'component_index': index,
                'component_kind': key[0],
                'permanent_id': permanent_id,
                'comment_line': source.count(b'\n', 0, len(prefix) + entry.start()) + 1,
                'operation': entry[4].strip().decode('ascii'),
            }
    raise Rejected(f'{role} 无从 preorder 到具体 .si 操作的元件记录')


def analyze(root: Path, receipt: Path, board: str):
    capture_bytes = read_file(receipt, LOG_LIMIT)
    capture = json.loads(capture_bytes)
    log, windows, payloads = validate_stream(root, capture)

    def content(event: Event) -> bytes:
        return payloads[event.seq][HEADER.size:]

    board_sha = BOARDS[board]
    candidates = []
    for key, window in windows.items():
        bodies = (content(window[phase]) for phase in ('generate_return', 'compile_input')
                  if phase in window)
        if any(sha(canonical_source(body)) == board_sha for body in bodies):
            candidates.append(key)
    if len(candidates) != 1:
        raise Rejected(f'目标板请求不唯一（board={board}）：{candidates}')
    index, bodies, _ = _analyze_window(capture, windows[candidates[0]], payloads)
    return index, bodies['compile_input'], capture_bytes, log, payloads


def _analyze_window(
    capture: dict, window: dict[str, Event], payloads: dict[int, bytes],
) -> tuple[dict, dict[str, bytes], list[bytes]]:
    missing = set(PHASES) - window.keys()
    if missing:
        raise Rejected(f'目标请求缺原始阶段：{", ".join(sorted(missing))}')
    bodies = {phase: payloads[event.seq][HEADER.size:] for phase, event in window.items()}
    source = bodies['compile_input']
    if bodies['generate_return'] != source:
        raise Rejected('生成返回与编译器实收原始字节不符')
    entry, returned = bodies['preorder_enter'], bodies['preorder_return']
    generate = bodies['generate_enter']
    if len(entry) != 216 or len(returned) < 216 or len(generate) < 96:
        raise Rejected('preorder/generate 快照结构不完整')

    # preorder 第 3 参与 generate 第 4 参只是复用 caller 的同一个栈槽
    # （0x140260e9d movaps %xmm5,0x170(%rsp) 会覆盖它），所以地址相等不构成绑定。
    # 正确来源是 preorder 第 8 参输出的 +0x80：0x14025f4c2 读 0x310 → 0x14025f4d6 写 0x190
    # → 0x14025f4de eqcopy 到 0x1b0；0x1400d1210-1227 取长度/分配，0x1400d133b-138b 按 0x238 复制。
    # 判据：该头的 len 必须同时等于生成端头的 len 与生成端实际的记录条数；payload 地址不要求相等。
    entered = struct.unpack_from('<Q', entry, 0)[0]
    returned_third = struct.unpack_from('<Q', returned, 0)[0]
    if entered != returned_third:
        raise Rejected('preorder 第 3 实参出入不符')
    eighth_size, eighth_payload = struct.unpack_from('<QQ', returned, 24 + 0x80)
    gen_size, gen_payload = struct.unpack_from('<QQ', generate, 80)
    if not eighth_size or not eighth_payload:
        raise Rejected('preorder 第 8 参输出的 +0x80 为空')
    if eighth_size != gen_size:
        raise Rejected(f'preorder +0x80 的 len={eighth_size} 与生成端头 len={gen_size} 不符')
    gen_records, gen_end = records_from(generate, 96, gen_size, 'generate')
    # v6 起 generate 的 body 是「元件记录 + 端口块」：只要求记录区不越界，
    # 剩余字节由 require_ports 单独判（缺端口块时那里会要求 topology 才判 partial）。
    if gen_end > len(generate):
        raise Rejected('生成端的元件记录数与序列头不符')
    if gen_size != len(gen_records):
        raise Rejected('生成端记录条数与 preorder +0x80 的 len 不符')
    # 第 3 参的 payload 不再按未验证的 0x238 解析：那条流只是 caller 复用的栈槽，
    # 不是元件序列的本体（本体是 preorder 内部 nested 结构，未直接采，来源为指令证据）。
    known = {component(record) for record in gen_records}
    emits = {role: emitter_span(source, role, bodies[f'emit_{role}_before'],
                                bodies[f'emit_{role}_after'], known)
             for role in ('refresh', 'run')}
    index = {
        'version': 4, 'session_id': capture['session_id'], 'pid': capture['pid'],
        'request_index': window['begin'].request,
        'events': {phase: event.seq for phase, event in window.items()},
        'source_sha256': sha(source), 'emits': emits,
    }
    return index, bodies, gen_records


def require_ports(root: Path, index: dict) -> dict:
    """端口正文必须来自现场：generate_enter 的 body 里除了元件记录，还要有端口块。

    记录数组本身不含端口正文（只有 +0x30/+0x40 的 len/payload 头），所以「有端口头但无正文」
    不能冒充完整证据 —— 旧档 rv32im-v5-01 就是这种情形，只能判 partial。
    """
    seq = index['events'].get('generate_enter')
    if seq is None:
        raise Rejected('缺 generate_enter 阶段')
    path = root / f'e-{seq}.bin'
    stats, _ = _check_ports(path.read_bytes()[HEADER.size:], export=False)
    return stats


def _check_ports(blob: bytes, *, export: bool) -> tuple[dict, tuple[RunPort, ...]]:
    if len(blob) < 96:
        raise Rejected('generate_enter 快照结构不完整')
    size = struct.unpack_from('<Q', blob, 80)[0]
    records_bytes = size * STRIDE
    ports_at = 96 + records_bytes
    if len(blob) <= ports_at:
        raise Rejected('缺端口正文：只有元件记录，不能判为完整证据（partial）')
    # 完备性判据：每条元件记录都有「输入一条 + 输出一条」，且端口条目的 length
    # 必须等于记录里 +0x30/+0x40 的头。只数条目数是不够的 —— 删掉一个块后
    # 条目数仍可能大于 0，那种情况必须被拒绝（缺证不能当完整）。
    seen: dict[tuple[int, int], int] = {}
    ports: list[RunPort] = []
    complete = partial = 0
    offset = ports_at
    port_stride = 0x50
    while offset + 12 <= len(blob):
        index_in, side, state, length = struct.unpack_from('<IBBH', blob, offset)
        offset += 12
        body = 0 if state else length * port_stride
        if offset + body > len(blob):
            raise Rejected('端口正文越界')
        items_at = offset
        offset += body
        if side not in (0, 1):
            raise Rejected(f'端口方向非法：{side}')
        if index_in >= size:
            raise Rejected(f'端口块引用越界的元件下标：{index_in} >= {size}')
        key = (index_in, side)
        if key in seen:
            raise Rejected(f'端口块重复：元件 {index_in} 方向 {side}')
        seen[key] = length
        record = blob[96 + index_in * STRIDE: 96 + (index_in + 1) * STRIDE]
        expected = struct.unpack_from('<Q', record, 0x30 if side == 0 else 0x40)[0]
        if length != expected:
            raise Rejected(f'元件 {index_in} 方向 {side} 的端口数 {length} '
                           f'与记录头 {expected} 不符')
        if state:
            partial += 1
        else:
            complete += 1
            if export:
                direction: Literal['in', 'out'] = 'in' if side == 0 else 'out'
                for pin in range(length):
                    at = items_at + pin * port_stride
                    net = struct.unpack_from('<Q', blob, at + 8)[0]
                    bits = struct.unpack_from('<Q', blob, at + 0x38)[0]
                    ports.append(RunPort(index_in, direction, pin, net, bits))
    missing = [(i, s) for i in range(size) for s in (0, 1) if (i, s) not in seen]
    if missing:
        raise Rejected(f'缺端口块（缺证不能判为完整）：{missing[:8]}'
                       f'{"…" if len(missing) > 8 else ""} 共 {len(missing)} 条')
    if offset != len(blob):
        raise Rejected('端口块尾部有多余字节')
    stats = {'entries': len(seen), 'complete': complete, 'partial': partial, 'records': size}
    return stats, tuple(ports)


def has_port_body(root: Path, index: dict) -> bool:
    """快照里到底有没有端口区。决定「缺 = 未知」还是「缺 = 证据不完整」。

    这两件事完全不同：小反馈板的 generate_enter 只有元件记录、没有端口区，那是**没有采到**
    （未知）；RV32IM 有端口区却缺一块，那是**证据不完整**（必须拒绝）。判据只看字节布局，
    不看错误措辞 —— 按消息文本分流会在改一处措辞时静默放宽。
    """
    seq = index['events'].get('generate_enter')
    if seq is None:
        raise Rejected('缺 generate_enter 阶段')
    blob = (root / f'e-{seq}.bin').read_bytes()[HEADER.size:]
    if len(blob) < 96:
        raise Rejected('generate_enter 快照结构不完整')
    size = struct.unpack_from('<Q', blob, 80)[0]
    return len(blob) > 96 + size * STRIDE


def check(root: Path, board: str = 'feedback', require_topology: bool = False):
    if board not in BOARDS:
        raise Rejected(f'unknown board: {board}（可选 {sorted(BOARDS)}）')
    index, source, _, _, _ = analyze(root, root / 'collect.json', board)
    # 端口统计不算归档索引的一部分（索引必须与 build 时逐字相同）；
    # 它只作为 require_topology 的独立判据，不回写 index。
    ports = require_ports(root, index) if require_topology else None
    if (json.loads(read_file(root / 'request.json', LOG_LIMIT)) != index
            or read_file(root / 'request.si', FILE_LIMIT) != source):
        raise Rejected('归档索引或 .si 与原始现场流不符')
    if ports is not None:
        index = dict(index, ports=ports)
    return index


def export_run_archive(root: Path, *, board: str, request_index: int) -> RunArchive:
    """导出已核 Counter/RV32IM 请求。记录按生成表下标排列，动作顺序需独立取证。"""
    approved_request, approved_sha = _RUN_WINDOWS.get(board, (None, None))
    if request_index != approved_request or approved_sha is None:
        raise Rejected(f'未核准的离线归档请求：{board} request={request_index}')

    try:
        capture = json.loads(read_file(root / 'collect.json', LOG_LIMIT))
        saved_index = json.loads(read_file(root / 'request.json', LOG_LIMIT))
    except (UnicodeError, json.JSONDecodeError) as error:
        raise Rejected(f'归档收据 JSON 无效：{error}') from error
    if not isinstance(capture, dict) or not isinstance(saved_index, dict):
        raise Rejected('归档收据必须是 JSON 对象')
    _, windows, payloads = validate_stream(root, capture)
    window = windows.get(request_index)
    if window is None:
        raise Rejected(f'归档中没有 {board} request={request_index}')
    index, bodies, records = _analyze_window(capture, window, payloads)
    source = bodies['compile_input']
    expected_index = index
    if board == 'counter':
        counter_keys = ('version', 'request_index', 'source_sha256')
        expected_index = {key: index[key] for key in counter_keys}
    if (
        saved_index != expected_index
        or read_file(root / 'request.si', FILE_LIMIT) != source
    ):
        raise Rejected('归档索引或 .si 与原始现场流不符')

    preorder = bodies['preorder_return']
    count, order_pointer = struct.unpack_from('<2Q', preorder, 24)
    generate = bodies['generate_enter']
    generate_pointer = struct.unpack_from('<Q', generate, 88)[0]
    if count != len(records) or not order_pointer or not generate_pointer:
        raise Rejected('preorder 下标序列头或生成表头不符')
    preorder_records, end = records_from(preorder, 216, count, 'preorder')
    if (
        end != len(preorder)
        or list(map(component, preorder_records)) != list(map(component, records))
    ):
        raise Rejected('preorder 元件表与 generate_enter 不符')
    stats, ports = _check_ports(generate, export=True)
    if stats['partial']:
        raise Rejected('离线发射需要完整端口正文')
    for role in ('refresh', 'run'):
        before = bodies[f'emit_{role}_before']
        emitter_count = struct.unpack_from('<Q', before, 8)[0]
        table, _ = records_from(before, 24, emitter_count, role)
        if table != records:
            raise Rejected(f'{role} 元件表与 generate_enter 不符')

    window_sha = sha(''.join(f'{window[phase].sha}\n' for phase in PHASES).encode('ascii'))
    if window_sha != approved_sha:
        raise Rejected(f'{board} request={request_index} 与已核归档的事件摘要不符')
    refresh_start, refresh_stop = index['emits']['refresh']['bytes']
    start, stop = index['emits']['run']['bytes']
    return RunArchive(
        board=board,
        exe_sha256=capture['exe_sha256'],
        compiler_sha256=capture['compiler_sha256'],
        session_id=index['session_id'],
        pid=index['pid'],
        request_index=index['request_index'],
        source_sha256=index['source_sha256'],
        generate_sha256=window['generate_enter'].sha,
        source=source,
        events=tuple(index['events'].items()),
        refresh_span=(refresh_start, refresh_stop),
        run_span=(start, stop),
        records=tuple(records),
        ports=ports,
        preorder_index_count=count,
    )
