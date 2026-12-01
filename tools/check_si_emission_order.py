"""Compare a captured native emission order with the two SI mode snapshots."""

import argparse
import json
import struct
import sys
from pathlib import Path

from services.bench_evidence import canonical_source
from services.circuit_graph import COMPONENT
from services.si_archive import (
    BOARDS,
    HEADER,
    LOG_LIMIT,
    PREORDER_ORDER_TAG,
    PREORDER_RECORDS_AT,
    STRIDE,
    Rejected,
    _analyze_window,
    _check_ports,
    component,
    parse_preorder_order,
    read_file,
    records_from,
    sha,
    validate_stream,
)

REFERENCE_BOARDS = {
    'counter': '5164a648a3e5b0dae4cea3a9bd2e162b78c5274ae27109d3586aea804a09a94c',
    'rv32im': BOARDS['rv32im'],
}


def observe_mode(source: bytes, span: list[int], records: list[bytes]) -> dict:
    start, stop = span
    lines = source[start:stop].decode('utf-8').splitlines()
    markers = []
    for line_number, line in enumerate(lines):
        match = COMPONENT.match(line)
        if match is not None:
            index, width, permanent_id = map(int, match.group(1, 3, 4))
            if index >= len(records) or component(records[index])[1] != permanent_id:
                raise Rejected(f'SI 元件注释与记录表不符：下标 {index}')
            markers.append((line_number, index, width))
    indices = tuple(index for _, index, _ in markers)
    if len(set(indices)) != len(indices):
        raise Rejected('SI 元件注释重复')
    boundaries = [line_number for line_number, _, _ in markers[1:]] + [len(lines)]
    silent = []
    for position, ((line_number, index, _), end) in enumerate(zip(markers, boundaries)):
        if not any(line.strip() and not line.lstrip().startswith('//')
                   for line in lines[line_number + 1:end]):
            silent.append({'annotation_position': position, 'record_index': index})
    return {
        'indices': indices,
        'negative_width': [index for _, index, width in markers if width < 0],
        'no_code': silent,
    }


def check_order(root: Path, receipt: Path, board: str, request: int,
                *, observe_only: bool) -> dict:
    capture = json.loads(read_file(receipt, LOG_LIMIT))
    if not isinstance(capture, dict):
        raise Rejected('归档收据必须是 JSON 对象')
    _, windows, events = validate_stream(root, capture)
    window = windows.get(request)
    if window is None or not {'preorder_return', 'generate_enter'} <= window.keys():
        raise Rejected(f'缺请求 {request} 的 preorder_return/generate_enter')
    preorder = events[window['preorder_return'].seq][HEADER.size:]
    generate = events[window['generate_enter'].seq][HEADER.size:]
    if len(generate) < 96:
        raise Rejected('generate_enter 快照结构不完整')
    count = struct.unpack_from('<Q', generate, 80)[0]
    table, _ = records_from(preorder, PREORDER_RECORDS_AT, count, 'preorder')
    order = None if observe_only else parse_preorder_order(preorder, record_count=count)

    index, bodies, records = _analyze_window(capture, window, events)
    source = bodies['compile_input']
    if sha(canonical_source(source)) != REFERENCE_BOARDS[board]:
        raise Rejected(f'板身份不符：{board}')
    if list(map(component, table)) != list(map(component, records)):
        raise Rejected('preorder 与 generate 的记录身份不符')
    ports, _ = _check_ports(generate, export=False)
    if ports['partial']:
        raise Rejected('发射对照需要完整端口正文')
    for role in ('refresh', 'run'):
        before = bodies[f'emit_{role}_before']
        emitter_count = struct.unpack_from('<Q', before, 8)[0]
        emitter_records, _ = records_from(before, 24, emitter_count, role)
        if emitter_records != records:
            raise Rejected(f'{role} 元件表与 generate_enter 不符')

    modes = {}
    for role, emit in index['emits'].items():
        observation = observe_mode(source, emit['bytes'], records)
        observed = observation.pop('indices')
        visible = set(observed)
        if order is not None and order != observed:
            raise Rejected(f'原生下标顺序与 {role} 注释顺序不符')
        if order is not None:
            positions = {index: position for position, index in enumerate(order)}
            for silent in observation['no_code']:
                silent['native_position'] = positions[silent['record_index']]
        observation['without_annotation'] = sorted(set(range(count)) - visible)
        observation['annotation_count'] = len(observed)
        observation['annotation_order_sha256'] = sha(struct.pack(f'<{len(observed)}q', *observed))
        modes[role] = observation
    tail = preorder[PREORDER_RECORDS_AT + count * STRIDE:]
    return {
        'verdict': 'observations_only' if observe_only else 'verified',
        'board': board,
        'session_id': capture['session_id'],
        'request': request,
        'preorder_event': window['preorder_return'].seq,
        'records': count,
        'pins': sum(struct.unpack_from('<Q', rec, offset)[0] for rec in records
                    for offset in (0x30, 0x40)),
        'order_trailer_bytes': len(tail),
        'mode_observations': modes,
        **({'native_order_sha256': sha(tail[len(PREORDER_ORDER_TAG):]),
            'native_indices': order} if order is not None else {}),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('--receipt', type=Path)
    parser.add_argument('--board', choices=REFERENCE_BOARDS, required=True)
    parser.add_argument('--request', type=int, required=True)
    parser.add_argument('--observe-only', action='store_true',
                        help='Report the legacy SI oracle without admitting a candidate order.')
    args = parser.parse_args()
    receipt = args.receipt if args.receipt is not None else args.archive / 'collect.json'
    try:
        result = check_order(args.archive, receipt, args.board, args.request,
                             observe_only=args.observe_only)
    except (OSError, ValueError) as error:
        print(f'reject: {error}', file=sys.stderr)
        return 1
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
