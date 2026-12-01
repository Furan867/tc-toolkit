#!python3
"""用 Counter request 4 的关卡脚本验证一次连续离线 run。

`--archive` 指定只读归档。`--work` 必须是新目录，保存探针 SI、原始日志和逐拍 JSON。
`--candidate` 接受完整候选 SI，允许替换归档 run 发射段，两侧使用同一个关卡脚本。
`--compiler simplexc` 固定使用 simplexc CLI 的 O2 管线，默认保留原厂编译器参考。
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

from check_tick_plan import CLI, HOST_DIR, OBJS, ROOT, STDLIB, run
from recompile_corpus import compile_one

sys.path.insert(0, str(ROOT))
from services import circuit_graph, si_archive

REQUEST = 4
SOURCE_SHA = '8a2a31b9c6f207b3303df05fdf169240b48db3bf2f599fd12738d67b785062ea'
LAST_TICK = 382
NEW_STATE = 382
OLD_CACHE = 383
TRACE_ROW = struct.Struct('<H6B2Q')
TRACE_NAME = 'output_history_pins'
CALLBACK = b'    def check_output(cycle: Int, input: Input, output: Output) TestResult {'
RUN_ACTIONS = (
    ('set', b'var vid378 = U1 level_input.set'),
    ('value', b'var vid376 = U8 level_input.value'),
    ('load_old', b'let value_4 = load(<U8>, #SIMULATION_STATE + 382)'),
    ('cache_old', b'store(#SIMULATION_STATE + 383, value_4)'),
    ('split_old', b'let input_21 = (U8 vid260)'),
    ('make_increment', b'var vid374 = U8 '),
    ('select', b'var vid380 = U8 (U1 vid378) & 1 == 0 ? (U8 vid374) : (U8 vid376)'),
    ('commit_new', b'store(#SIMULATION_STATE + 382, U8 ((U8 vid380)))'),
    ('level_output', b'level_output.output = U8 ((U8 vid260))'),
)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_json(path: Path, limit: int) -> dict:
    try:
        return json.loads(si_archive.read_file(path, limit))
    except ValueError as exc:
        raise ValueError(f'{path}：{exc}') from exc


@dataclass
class CounterArchive:
    source: bytes
    start: int
    stop: int
    capture: dict
    snapshot_sha: str
    records: list[dict]
    ports: list[dict]
    actions: list[tuple[int, bool, list[str]]]


def archive_input(archive: Path) -> CounterArchive:
    capture = read_json(archive / 'collect.json', si_archive.LOG_LIMIT)
    _, windows, payloads = si_archive.validate_stream(archive, capture)
    events = windows[REQUEST]
    require(tuple(events) == si_archive.PHASES, 'Counter 请求缺阶段')
    index = {'events': {phase: event.seq for phase, event in events.items()}}
    body = {phase: payloads[event.seq][si_archive.HEADER.size:]
            for phase, event in events.items()}
    source = si_archive.read_file(archive / 'request.si', si_archive.FILE_LIMIT)
    require(si_archive.sha(source) == SOURCE_SHA
            and source == body['generate_return'] == body['compile_input'],
            'Counter 原始 SI 与请求 4 不符')
    ports = si_archive.require_ports(archive, index)
    require(ports['partial'] == 0, 'Counter 端口正文不全')
    snapshot = circuit_graph._snapshot(archive, index)
    require(snapshot['blob'] == body['generate_enter'], 'M2 快照与核验的事件载荷不符')
    records = circuit_graph._records(snapshot)
    count = len(records)
    pre = body['preorder_return']
    order_count, order_pointer = struct.unpack_from('<2Q', pre, 24)
    table_count, table_pointer = struct.unpack_from('<2Q', pre, 24 + 0x80)
    require(order_count == table_count == count and order_pointer and table_pointer
            and len(pre) == 216 + count * si_archive.STRIDE,
            'preorder 下标序列头或元件表不符')
    blocks = circuit_graph._port_blocks(snapshot)
    port_items = [port for block in blocks.values() for port in block]
    nets, _ = circuit_graph._nets_and_edges(port_items)
    generate = snapshot['blob']
    generate_table, generate_end = si_archive.records_from(generate, 96, count, 'generate')
    preorder_table, _ = si_archive.records_from(pre, 216, count, 'preorder')
    require(list(map(si_archive.component, preorder_table))
            == list(map(si_archive.component, generate_table)),
            'preorder 元件 kind 或永久 ID 与 generate_enter 不符')
    known = {si_archive.component(record) for record in generate_table}
    spans = {}
    for role in ('refresh', 'run'):
        before = body[f'emit_{role}_before']
        table, end = si_archive.records_from(before, 24, count, role)
        require(b''.join(table) == generate[96:generate_end],
                f'{role} 元件表与 generate_enter 不符')
        spans[role] = si_archive.emitter_span(source, role, before,
                                             body[f'emit_{role}_after'], known)['bytes']
        require(end + spans[role][0] == len(before), f'{role} 文本起点不符')
    print('ARCHIVE ' + json.dumps({'path': str(archive), 'session': capture['session_id'],
                                   'request': REQUEST, 'events': index['events'],
                                   'sha256': SOURCE_SHA, 'spans': spans, 'ports': ports},
                                  sort_keys=True), flush=True)
    for net in nets:
        if net['id'] in (260, 374, 376, 378, 380):
            print('NET ' + json.dumps(net, sort_keys=True), flush=True)
    start, stop = spans['run']
    actions = print_run_order(source, start, stop, records, order_count)
    return CounterArchive(source, start, stop, capture, events['generate_enter'].sha,
                          records, port_items, actions)


def print_run_order(source: bytes, start: int, stop: int, records: list[dict],
                    order_count: int) -> list[tuple[int, bool, list[str]]]:
    emitted = source[start:stop]
    lines = {}
    for name, statement in RUN_ACTIONS:
        require(emitted.count(statement) == 1, f'发射段语句无法唯一定位：{name}')
        lines[name] = source.count(b'\n', 0, start + emitted.index(statement)) + 1
    require(list(lines.values()) == sorted(set(lines.values())), '同请求发射语句次序不符')
    actions = []
    by_index = {str(record['index']): record for record in records}
    kinds_by_code = {}
    codes_by_kind = {}
    for line in emitted.decode('utf-8').splitlines():
        match = circuit_graph.COMPONENT.match(line)
        if match:
            node, kind, _, permanent_id = match.groups()
            record = by_index.get(node)
            require(record is not None and record['permanent_id'] == permanent_id,
                    f'注释中的记录身份与现场表不符：{line}')
            code = record['kind']
            require(kinds_by_code.setdefault(code, kind) == kind
                    and codes_by_kind.setdefault(kind, code) == code,
                    f'观察到的元件标签与记录 kind 不一致：{line}')
            actions.append((record['index'], 'LATE' in line.split()[4:5], []))
        elif line.strip():
            require(bool(actions), '观察到元件动作之外的发射文本')
            actions[-1][2].append(line.strip())
    comments = [record for record, _, _ in actions]
    require(len(comments) == order_count and sorted(comments) == sorted(map(int, by_index)),
            '观察到的动作未覆盖全部记录或含重复')
    print('ORDER ' + json.dumps({'statement_lines': lines, 'annotated_blocks': comments,
                                  'preorder_order_count': order_count,
                                  'preorder_order_indices_saved': False}), flush=True)
    return actions


def with_tick_probe(source: bytes) -> bytes:
    require(source.count(CALLBACK) == 1, '无法唯一定位关卡输出回调')
    require(source.count(TRACE_NAME.encode()) == 1, '探针缓冲已被该 SI 使用')
    # 关卡回调位于电路段之后且在 cycle 递增之前，最终公共拍号确认最后一条记录已提交。
    probe = f'''
        if cycle >= 0 && cycle <= {LAST_TICK} {{
            let trace_addr = {TRACE_NAME} + cycle * {TRACE_ROW.size}
            store(trace_addr, U16 (cycle + 1))
            store(trace_addr + 2, U8 output.output)
            store(trace_addr + 3, U8 output.output_is_z)
            store(trace_addr + 4, load(<U8>, #SIMULATION_STATE + {OLD_CACHE}))
            store(trace_addr + 5, load(<U8>, #SIMULATION_STATE + {NEW_STATE}))
            store(trace_addr + 6, U8 input.set)
            store(trace_addr + 7, U8 input.value)
            store(trace_addr + 8, U64 input_replay[0])
            store(trace_addr + 16, U64 input_replay[1])
        }}'''
    newline = b'\r\n' if b'\r\n' in source else b'\n'
    return source.replace(CALLBACK, CALLBACK + probe.encode().replace(b'\n', newline))


def read_level_ui(spec, host) -> int:
    # 原样运行没有探针。关卡 check_output 把实际 output 格式化到 table[5][1]。
    address = spec.addr('ui_buffer') + 120000
    length = host.rd_u64(address)
    require(0 < length <= 3, f'关卡 UI 输出长度异常：{length}')
    text = ctypes.string_at(address + 8, length)
    try:
        return int(text)
    except ValueError as exc:
        raise ValueError(f'关卡 UI 输出异常：{text!r}') from exc


def file_identity(path: Path) -> dict:
    with path.open('rb') as file:
        return {'path': str(path), 'sha256': hashlib.file_digest(file, 'sha256').hexdigest()}


def compile_simplexc(program: Path, blob_path: Path, source_sha: str) -> tuple[bytes, int, str]:
    entry_path = Path(str(blob_path) + '.entry')
    stubs_path = Path(str(blob_path) + '.stubs')
    command = [CLI, '--src', program, '--stdlib', STDLIB, '--objs-dir', OBJS,
               '--out', blob_path, '--timing']
    inputs = {'cli': CLI, 'llvm': CLI.with_name('LLVM-C.dll'), 'stdlib': STDLIB,
              'entry_shim': OBJS / 'entry_shim.o', 'runtime': OBJS / 'rt_min.o'}
    print('COMPILER ' + json.dumps({
        'mode': 'simplexc', 'optimizer': 'default<O2>', 'codegen': 'Default',
        'command': [str(arg) for arg in command], 'cwd': str(ROOT),
        'source_sha256': source_sha,
        'inputs': {key: file_identity(path) for key, path in inputs.items()},
    }, sort_keys=True), flush=True)
    result = run(command, timeout=15)
    print(result.stdout, end='', flush=True)
    print(result.stderr, end='', file=sys.stderr, flush=True)
    require(result.returncode == 0, f'simplexc 编译失败：{result.returncode}')
    blob = blob_path.read_bytes()
    entry_data = entry_path.read_bytes()
    entry = int(entry_data, 16)
    print('SIDECARS ' + json.dumps({
        'entry': {'path': str(entry_path), 'sha256': si_archive.sha(entry_data)},
        'stubs': file_identity(stubs_path),
    }, sort_keys=True), flush=True)
    return blob, entry, str(stubs_path)


def execute(program: Path, out: Path, trace: bool, compiler: str) -> None:
    sys.path.insert(0, str(HOST_DIR))
    import host

    dll_path = Path(host.DLL_PATH)
    dll_hash = si_archive.sha(si_archive.read_file(dll_path, si_archive.FILE_LIMIT))
    require(dll_hash == si_archive.COMPILER_SHA, f'宿主原厂 DLL SHA-256 不符：{dll_hash}')
    source = si_archive.read_file(program, si_archive.FILE_LIMIT)
    source_sha = si_archive.sha(source)
    blob_path = out.with_suffix('.bin')
    stub_path = None
    if compiler == 'simplexc':
        blob, entry, stub_path = compile_simplexc(program, blob_path, source_sha)
        length = len(blob)
        header = length | (1 << 62)
    else:
        print('COMPILER ' + json.dumps({
            'mode': 'reference', 'path': str(dll_path), 'sha256': dll_hash,
            'config': 'compile export, flags=0', 'source_sha256': source_sha,
        }, sort_keys=True), flush=True)
        with os.add_dll_directory(str(dll_path.parent)):
            dll = ctypes.CDLL(str(dll_path))
            blob, entry, length = compile_one(dll, source)
        header = length
    require(length == len(blob) and header == int.from_bytes(blob[:8], 'little')
            and 0 <= entry < length - 8, '产物头或入口不符')
    if compiler == 'reference':
        blob_path.write_bytes(blob)
    print('LOAD ' + json.dumps({
        'source': str(program), 'source_sha256': source_sha, 'trace': trace,
        'blob': str(blob_path), 'blob_sha256': si_archive.sha(blob),
        'length': length, 'entry': hex(entry),
        'host_dll': {'path': str(dll_path), 'sha256': dll_hash}, 'stubs': stub_path,
    }, sort_keys=True), flush=True)

    spec = host.simspec.SimSpec.parse(str(program))
    state = spec.addr('SIMULATION_STATE')
    trace_addr = spec.addr(TRACE_NAME)
    trace_size = (LAST_TICK + 1) * TRACE_ROW.size
    next_object = min(addr for addr in spec.all_addrs() if addr > trace_addr)
    require(trace_addr + trace_size <= next_object, '探针缓冲与下一声明对象相交')
    sim = host.Host(spec, blob, entry, budget=10, stub_path=stub_path)
    host.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
    sim.setup()
    try:
        require(any(lo <= trace_addr and trace_addr + trace_size <= lo + size
                    for lo, size in sim.regions), '探针缓冲未完整映射')
        snap = sim.tick(LAST_TICK)
        summary = {k: snap[k] for k in ('reason', 'alive', 'sim_cycle', 'sim_target_cycle',
                                        'sim_last_command_id', 'sim_running', 'sim_test_result')}
        print('RUN ' + json.dumps(summary, sort_keys=True), flush=True)
        summary.update(short_circuit=host.rd_u64(sim.state + (
            sim.ST['sim_short_circuit_component_id_1'] * 8)),
                       output=read_level_ui(spec, host),
                       cache=ctypes.c_uint8.from_address(state + OLD_CACHE).value,
                       state=ctypes.c_uint8.from_address(state + NEW_STATE).value)
        print('COMMIT ' + json.dumps(summary, sort_keys=True), flush=True)
        ticks = []
        if trace:
            raw = ctypes.string_at(trace_addr, trace_size)
            for values in TRACE_ROW.iter_unpack(raw):
                marker, output, high_z, cache, new_state, set_bit, value, replay_set, replay_value = (
                    values
                )
                row = dict(tick=marker - 1, set=set_bit, value=value, output=output,
                           high_z=high_z, cache=cache, state=new_state,
                           replay_set=replay_set, replay_value=replay_value)
                ticks.append(row)
                print('TICK ' + json.dumps(row, sort_keys=True), flush=True)
    finally:
        close_status = sim.close()
        print(f'CLOSE {close_status}', flush=True)
    require(close_status == 'exited_clean', '离线线程未正常退出')
    out.write_text(json.dumps({'commit': summary, 'ticks': ticks}, indent=2) + '\n',
                   encoding='utf-8')


def check_commit(commit: dict) -> None:
    expected = dict(reason='ok', alive=True, sim_cycle=LAST_TICK, sim_target_cycle=LAST_TICK,
                    sim_last_command_id=1, sim_running=0, sim_test_result=0, short_circuit=0)
    require(all(commit[k] == v for k, v in expected.items()), f'run 未提交：{commit}')


def check_ticks(result: dict) -> None:
    check_commit(result['commit'])
    ticks = result['ticks']
    require(len(ticks) == LAST_TICK + 1, f'逐拍记录数错误：{len(ticks)}')
    state = 0
    for n, row in enumerate(ticks):
        old = state
        set_bit = 1 if n == 127 else 0
        state = 3 if set_bit else (old + 1) % 256
        expected = dict(tick=n, set=set_bit, output=old, high_z=0, cache=old, state=state,
                        replay_set=set_bit, replay_value=row['value'])
        if set_bit or n == 0:
            expected['value'] = 3 if set_bit else 0
        require(all(row[k] == v for k, v in expected.items()),
                f'关卡拍 {n}：期望 {expected}，实测 {row}')
    for key in ('output', 'cache', 'state'):
        require(result['commit'][key] == ticks[-1][key], f'最后一拍 {key} 未发布')


def run_program(program: Path, work: Path, name: str, trace: bool, compiler: str) -> dict:
    result = work / f'{name}.json'
    log = work / f'{name}.log'
    command = [sys.executable, '-B', '-u', Path(__file__).resolve(),
               '--compiler', compiler, '--execute', program, result]
    if trace:
        command.append('--trace')
    completed = run(command, timeout=30)
    log.write_text(completed.stdout + completed.stderr, encoding='utf-8')
    require(completed.returncode == 0, f'{name} 退出 {completed.returncode}，见 {log}')
    return read_json(result, si_archive.FILE_LIMIT)


def check_archive(archive: Path, work: Path, candidate: Path | None, compiler: str) -> None:
    prepared = archive_input(archive)
    source, start, stop = prepared.source, prepared.start, prepared.stop
    candidate_source = (si_archive.read_file(candidate, si_archive.FILE_LIMIT)
                        if candidate is not None else None)
    if candidate_source is not None:
        require(candidate_source.startswith(source[:start])
                and candidate_source.endswith(source[stop:])
                and len(candidate_source) >= start + len(source) - stop,
                '候选必须逐字节保留归档 run 发射段之外的源码')
    work.mkdir(parents=True, exist_ok=False)
    original = run_program(archive / 'request.si', work, 'original', False, compiler)
    check_commit(original['commit'])
    probe = work / 'original-probe.si'
    probe.write_bytes(with_tick_probe(source))
    reference = run_program(probe, work, 'original-probe', True, compiler)
    check_ticks(reference)
    require(reference['commit'] == original['commit'], '探针版与原样版最终提交不一致')
    if candidate is not None and candidate_source is not None:
        unprobed = run_program(candidate, work, 'candidate', False, compiler)
        probe = work / 'candidate-probe.si'
        probe.write_bytes(with_tick_probe(candidate_source))
        actual = run_program(probe, work, 'candidate-probe', True, compiler)
        check_ticks(actual)
        for ref, row in zip(reference['ticks'], actual['ticks']):
            require(ref == row, f'候选与原版逐拍不一致：{ref} != {row}')
        check_commit(unprobed['commit'])
        require(unprobed['commit'] == original['commit'] == actual['commit'],
                f'候选无探针最终提交不一致：原样 {original["commit"]}，'
                f'候选 {unprobed["commit"]}，候选探针 {actual["commit"]}')
        print('PASS  两臂无探针最终提交及探针逐拍记录一致')
    print(f'PASS Counter {compiler}：一次 run 提交至拍 {LAST_TICK}，'
          f'共 {LAST_TICK + 1} 条关卡记录')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path, help='Counter request 4 归档目录')
    parser.add_argument('--work', type=Path, help='新建的日志目录')
    parser.add_argument('--candidate', type=Path, help='完整候选 SI，仅 run 发射段可变')
    parser.add_argument('--compiler', choices=('reference', 'simplexc'), default='reference')
    parser.add_argument('--execute', type=Path, nargs=2, help=argparse.SUPPRESS)
    parser.add_argument('--trace', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        if args.execute:
            program, out = args.execute
            execute(program.resolve(), out.resolve(), args.trace, args.compiler)
        elif args.archive is not None and args.work is not None:
            candidate = args.candidate.resolve() if args.candidate is not None else None
            check_archive(args.archive.resolve(), args.work.resolve(), candidate, args.compiler)
        else:
            parser.error('需要 --archive 和 --work')
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as exc:
        print(f'FAIL Counter：{exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
