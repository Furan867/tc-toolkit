#!python3
"""Re-emit the eight RV32IM device blocks and run the resulting full archive offline."""

import argparse
import ctypes
from dataclasses import dataclass
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

from check_run_families import CLI_SHA256, FLAGS, LLVM_SHA256, PLAN_SHA256, require
from services.circuit_graph import COMPONENT
from services.si_archive import COMPILER_SHA, Rejected, component, export_run_archive, sha
from services.si_saved_indexers import read_archived_saved_boards

HOST_DIR = Path('simplexc/tools/host').resolve()
sys.path.insert(0, str(HOST_DIR))
import host

KINDS = {87: ('halt', 0x140232574, 4), 91: ('screen', 0x14023090d, 2),
         92: ('time', 0x1402308b1, 1), 93: ('coordinate_keyboard', 0x14022f31b, 1)}
STD_LIBRARY = Path('simplexc/corpus/stdlib_prefix.si').resolve()
COMMIT = b'            cycle += 1 // Do this late'
TRACE_ROW = struct.Struct('<10Q')
LATE_STATE_WRITE = b'store(#SIMULATION_STATE + 3271, U32 ((U32 vid2902)))'
CALLBACK_OFFSET = 1024
COORDINATE_QUEUE = '#SIMULATION_KEYBOARD_COORDINATE'


@dataclass(frozen=True)
class Block:
    start: int
    end: int
    indent: bytes
    body: bytes


def blocks(archive, span):
    base, end = span
    lines = archive.source[base:end].splitlines(keepends=True)
    headers = []
    for line in lines:
        text = line.decode('utf-8').rstrip('\r\n')
        match = COMPONENT.fullmatch(text)
        if match:
            index = int(match[1])
            require(0 <= index < len(archive.records), 'invalid action index')
            kind, permanent_id = component(archive.records[index])
            require(permanent_id == int(match[4]), f'#{index}: header identity mismatch')
            if kind in KINDS:
                name = 'keyboard' if kind == 93 else KINDS[kind][0]
                require(match[2] == f'com_{name}', f'#{index}: wrong device header')
            headers.append((index, base, base + len(line), line.split(b'//', 1)[0]))
        base += len(line)
    result = {index: Block(start, stop, indent, archive.source[start:stop])
              for (index, _, start, indent), stop in zip(
                  headers, [*(item[1] for item in headers[1:]), end], strict=True)}
    require(len(result) == len(headers) == len(archive.records), 'incomplete action coverage')
    return result


def verify_native_dispatch(exe, expected_hash):
    pe = host.abs_scan.Pe(str(exe))
    require(sha(pe.data) == expected_hash, 'unreviewed native executable')
    def native_bytes(address, size):
        offset = pe.rva_to_off(address - 0x140000000)
        require(offset is not None, f'{address:#x}: unmapped native evidence')
        return pe.data[offset:offset + size]

    table = 0x140534a60
    for kind, (name, target, _) in KINDS.items():
        relative, = struct.unpack('<i', native_bytes(table + kind * 4, 4))
        require(table + relative == target, f'{name}: native jump table mismatch')
        branch = native_bytes(target, 11)
        require(branch[:5] == b'\x41\x80\x7d\x18\x00', f'{name}: native mode test changed')
        destinations = {87: (0x85, 0x140227e30), 91: (0x85, 0x140227e30),
                        92: (0x84, 0x140245b77), 93: (0x85, 0x14024567d)}
        condition, destination = destinations[kind]
        displacement, = struct.unpack_from('<i', branch, 7)
        require(branch[5:7] == bytes((0x0f, condition)) and target + 11 + displacement == destination,
                f'{name}: native mode branch changed')
        print(f'DISPATCH {kind} {name} {target:#x} mode_target={destination:#x}')

    for site, target in ((0x14047f19b, 0x14047b3a0), (0x14047f31e, 0x14047d450),
                         (0x14047d893, 0x1402f2d20), (0x14047b7fe, 0x14010f2e0)):
        call = native_bytes(site, 5)
        relative, = struct.unpack_from('<i', call, 1)
        require(call[0] == 0xe8 and site + 5 + relative == target,
                f'{site:#x}: native presenter call changed')
        print(f'PRESENTER {site:#x} -> {target:#x}')


def verified_device(archive, root, index):
    raw = archive.records[index]
    kind, permanent_id = component(raw)
    require(struct.unpack_from('<q', raw, 0x10)[0] == 0, f'#{index}: unexpected parent instance')
    saved, = (item for item in root.components if item.kind == kind and
              item.permanent_id == permanent_id and item.position == struct.unpack_from('<hhB', raw, 2))
    settings_count, = struct.unpack_from('<Q', raw, 0xa8)
    require(settings_count == len(saved.settings), f'#{index}: native settings count mismatch')
    name = KINDS[kind][0]
    if kind == 87:
        length, = struct.unpack_from('<Q', raw, 0xd0)
        require(not saved.settings and saved.bits == 1 and len(saved.text) == length,
                f'#{index}: unsupported halt configuration')
        return name, json.dumps(saved.text.decode('utf-8'), ensure_ascii=False)
    if kind == 91:
        bank, bank_tail = (struct.unpack_from('<Q', raw, field)[0] for field in (0x58, 0x70))
        require(not saved.settings and saved.bits == 8 and bank_tail - bank == 56,
                f'#{index}: unsupported screen configuration')
        return name, str(bank)
    if kind == 92:
        require(not saved.settings and saved.bits == 64, f'#{index}: unsupported time configuration')
        return name, ''
    if kind == 93:
        cache, = struct.unpack_from('<Q', raw, 0x70)
        require(saved.settings == (1,) and saved.bits == 8,
                f'#{index}: unsupported keyboard configuration')
        return name, str(cache)
    raise Rejected(f'#{index}: unknown device')


def packet(archive, index, device, indices, ports):
    _, permanent_id = component(archive.records[index])
    outputs = [port for port in ports if port.direction == 'out']
    local_nets = {port.net for port in outputs}
    externals = sorted({port.net for port in ports if port.direction == 'in' and
                        port.net > 1 and port.net not in local_nets})
    boundaries = []
    for port in ports:
        if port.net == 1 and port.bits == 0 and port.direction == 'in':
            require(port.record_index in (63, 45), f'unexpected disconnected device input {port}')
            continue
        same_net = [item for item in archive.ports if item.net == port.net
                    and component(archive.records[item.record_index])[0] != 78]
        readers = [item for item in same_net if item.direction == 'in']
        require(port.net > 1 and sum(item.direction == 'out' for item in same_net) == 1
                and readers and all(item.bits == port.bits for item in same_net),
                f'#{index}: unknown device port connectivity {port}')
        if port.direction == 'out':
            outside = any(reader.record_index not in indices for reader in readers)
            boundaries.append((port.record_index, port.pin, 1, int(outside)))
    identity = (archive.exe_sha256, archive.board, archive.session_id, archive.pid,
                archive.request_index, archive.source_sha256)
    rows = [('prepared_run', 1), ('identity', *identity), ('observed_region',),
            ('records', len(indices))]
    rows.extend((row, *component(archive.records[row])) for row in indices)
    rows.append(('ports', len(ports)))
    rows.extend((port.record_index, port.direction, port.pin, port.net, port.bits) for port in ports)
    rows.extend([('slots', 0), ('actions', len(indices))])
    rows.extend((row, 'early') for row in indices)
    rows.extend([('device', index, permanent_id, *device), ('external_input_nets', len(externals))])
    rows.extend((net,) for net in externals)
    rows.append(('output_boundaries', len(boundaries)))
    rows.extend(boundaries)
    rows.append(('end',))
    return ''.join(' '.join(map(str, row)).rstrip() + '\n' for row in rows)


def invoke(driver, path, payload):
    path.write_text(payload, encoding='utf-8', newline='\n')
    return subprocess.run([driver, path], capture_output=True, text=True, encoding='utf-8', timeout=10)


def checked_fragment(archive, index, block, driver, work, device, indices):
    ports = [port for port in archive.ports if port.record_index in indices]
    payload = packet(archive, index, device, indices, ports)
    result = invoke(driver, work / f'device-{index}.prepared', payload)
    require(result.returncode == 0, result.stderr)
    outputs = {}
    region = []
    for line in result.stdout.splitlines():
        match = re.fullmatch(r'RESULT (\d+) (\d+)', line)
        if match:
            net, value = map(int, match.groups())
            require(net not in outputs, f'#{index}: duplicate emitted device result')
            outputs[net] = f'runv{index}n{value}'
        else:
            region.append(re.sub(r'\b(runv|rundev)(\d+)', rf'\g<1>{index}n\2', line))
    require(set(outputs) == {port.net for port in ports if port.direction == 'out'},
            f'#{index}: emitted result port set changed')
    prefix = [f'let runin{port.net} = vid{port.net}' for port in ports
              if port.direction == 'in' and port.net > 1 and port.net not in outputs]
    suffix = [f'var vid{net} = {value}' for net, value in outputs.items()]
    require(block.body.strip() and region, f'#{index}: missing action body')
    return b''.join(block.indent + line.encode('utf-8') + b'\n'
                    for line in (*prefix, *region, *suffix)) + b'\n', payload


def splice(source, replacements):
    parts = []
    end = 0
    for start, stop, body in sorted(replacements):
        require(end <= start <= stop <= len(source), 'overlapping source replacements')
        parts.extend((source[end:start], body))
        end = stop
    parts.append(source[end:])
    return b''.join(parts)


def check_boundaries(archive, run, refresh, devices):
    for index, device in devices.items():
        name, argument = device
        outside = refresh[index].body
        if name == 'time':
            require(b'= time_component_last' in outside and b'time_component_last =' not in outside,
                    'refresh must publish the existing time')
        elif name == 'coordinate_keyboard':
            require(f'#SIMULATION_STATE + {argument}'.encode() in outside and
                    b'#SIMULATION_KEYBOARD_' not in outside and outside.count(b'store(') == 6,
                    'refresh must publish three cached keyboard outputs')
        else:
            require(not outside.strip(), f'#{index}: unexpected refresh effect')
        print(f'RECORD {index} {name} {argument}: run effect, refresh={"publish" if outside.strip() else "empty"}')
    require(tuple(run) == tuple(refresh), 'run/refresh action order disagrees')
    tail = archive.source[archive.run_span[1]:]
    cursor = 0
    for fragment in (b'cycle += 1 // Do this late', b'set_setting(sim_cycle, U64 cycle)',
                     b'#if in_scope("on_ui_update")', b'on_ui_update(level_input, level_output)',
                     b'cycle -= 1', b'mode_refresh()', b'cycle += 1', b'run_sim: while true',
                     b'mode_refresh()', b'#if in_scope("on_ui_update")'):
        index = tail.find(fragment, cursor)
        require(index >= cursor, f'outside-run order mismatch at {fragment!r}')
        cursor = index + len(fragment)


def check_negatives(archive, driver, work, packets):
    keyboard = packets[43]
    screen = packets[20]
    tests = (
        ('unknown-build', keyboard.replace(archive.exe_sha256, '0' * 64), 'unsupported run template build'),
        ('unknown-device', keyboard.replace('coordinate_keyboard', 'character_keyboard'),
         'unsupported device configuration'),
        ('unknown-boundary', keyboard.replace('45 0 1 1\n', '45 0 0 1\n'), 'unknown output boundary readers'),
        ('unknown-port', screen.replace('in 0 1859 1', 'in 0 1859 2'), 'template input width mismatch'),
        ('late-device', screen.replace('20 early', '20 late'), 'unsupported action phase'),
    )
    for name, payload, diagnostic in tests:
        result = invoke(driver, work / f'{name}.prepared', payload)
        require(result.returncode != 0 and not result.stdout and diagnostic in result.stderr,
                f'{name}: did not reject without a partial fragment: {result.stderr}')
        print(f'PASS rejected {name}')


def compile_full(cli, work, name, source):
    si, blob = (work / f'{name}.{ext}' for ext in ('si', 'bin'))
    si.write_bytes(source)
    result = subprocess.run([cli, '--src', si, '--stdlib', STD_LIBRARY,
                             '--objs-dir', cli.parent / 'objs', '--out', blob],
                            capture_output=True, text=True, encoding='utf-8', timeout=30)
    require(result.returncode == 0, result.stdout + result.stderr)
    print(f'PASS full archive compile {name}: {result.stdout.strip()}', flush=True)
    return si, blob


def probe_source(source, run, device_fragments, halt_records, callback):
    stimulus = {
        21: {1054: 'U1 (cycle != 0)', 1092: 'U8 255',
             1094: 'U24 (cycle == 0 ? 0x123456 : 0x812345)'},
        20: {1859: 'U1 (cycle == 0)', 1110: 'U8 3',
             1102: 'U24 (cycle == 0 ? 0xfedcba : 0x654321)'},
        43: {2057: 'U1 (cycle != 1)'},
    }
    for index, net in ((57, 2003), (75, 2133), (70, 2135)):
        stimulus[index] = {net: 'U1 (cycle == 2)' if index in halt_records else 'U1 0'}
    replacements = []
    for index, fragment in device_fragments.items():
        block = run[index]
        inputs = stimulus.get(index, {})
        prefix = [f'let testpin{net} = {value}' for net, value in inputs.items()]
        for net in inputs:
            fragment = re.sub(rb'\bvid' + str(net).encode() + rb'\b', f'testpin{net}'.encode(), fragment)
        if index == 44:
            prefix.append('if cycle == 1 { time_component_last = U64 9000000 }')
        if index == 43:
            prefix.extend([
                f'if cycle == -1 {{ store({COORDINATE_QUEUE} + 4096, U16 4088) }}',
                f'if cycle == -1 {{ store({COORDINATE_QUEUE} + 4088, U16 0xab01) }}',
                f'if cycle == 0 {{ store({COORDINATE_QUEUE} + 4098, U16 4096) }}',
                f'if cycle == 1 {{ store({COORDINATE_QUEUE} + 4098, U16 16) }}',
                f'if cycle == 2 {{ store({COORDINATE_QUEUE}, U16 0x7e00) }}',
            ])
        code = b''.join(block.indent + line.encode() + b'\n' for line in prefix)
        replacements.append((block.start, block.end, code + fragment))
    late = run[690]
    require(late.body.strip() == LATE_STATE_WRITE, 'late state target changed')
    replacements.append((late.start, late.start, late.indent +
                         b'vid2902 = U32 (0x12345600 + (cycle + 1))\n'))
    probe = [
        f'let testcommit = output_history_pins + (cycle + 1) * {TRACE_ROW.size}',
        'store(testcommit, U64 (cycle + 2))',
        'store(testcommit + 8, vid1022)',
        'store(testcommit + 16, load(<U64>, #SIMULATION_STATE + 3114))',
        'store(testcommit + 24, load(<U64>, #SIMULATION_STATE + 2970))',
        'store(testcommit + 32, U64 vid2060 | (U64 vid2062 << 8) | (U64 vid2064 << 16))',
        'store(testcommit + 40, U64 load(<U32>, #SIMULATION_STATE + 3206))',
        f'store(testcommit + 48, U64 load(<U16>, {COORDINATE_QUEUE} + 4096))',
        'store(testcommit + 56, U64 halt_run)',
        'store(testcommit + 64, U64 vid2066)',
        'store(testcommit + 72, U64 load(<U32>, #SIMULATION_STATE + 3271))',
    ]
    commit = source.index(COMMIT)
    replacements.append((commit, commit, b''.join(b' ' * 12 + line.encode() + b'\n' for line in probe)))
    if callback:
        code = f'''def on_ui_update(input: Input, output: Output) None {{
    if get_setting(sim_running) == 1 && get_setting(sim_cycle) == 3 {{
        store(output_history_pins + {CALLBACK_OFFSET}, load(<U64>, #SIMULATION_STATE + 3114))
        store(output_history_pins + {CALLBACK_OFFSET + 8}, U64 load(<U32>, #SIMULATION_STATE + 3206))
        store(output_history_pins + {CALLBACK_OFFSET + 16}, U64 load(<U32>, #SIMULATION_STATE + 3271))
    }}
}}

'''.encode()
        start = source.index(b'def mode_refresh()')
        replacements.append((start, start, code))
    return splice(source, replacements)


def check_probe(snapshot, diagnostic, callback):
    require(snapshot['sim_cycle'] == 3 and snapshot['sim_running'] == 0 and
            snapshot['sim_test_result'] == 0 and snapshot['sim_last_command_id'] == 1,
            'halt did not stop at cycle 2 and commit that tick')
    require(snapshot['error'] == diagnostic, 'wrong ordered halt diagnostic')
    rows = snapshot['trace']
    expected = [
        (1, 0x812345, 0, 0xab0101, 0x1ab01, 4096, 0, 0x101ab, 0x12345600),
        (2, 0x812345, 0xfedcba, 1, 0, 4096, 0, 0x100, 0x12345601),
        (3, 0x812345, 0xfedcba, 1, 0x10000, 4096, 0, 0x100, 0x12345602),
        (4, 0x812345, 0xfedcba, 0x7e0001, 0x17e00, 8, 1, 0x17e, 0x12345603),
    ]
    for row, oracle in zip(rows[:4], expected, strict=True):
        require(tuple(row[:1] + row[2:]) == oracle, f'wrong device trace row {row}, expected {oracle}')
    clocks = [row[1] for row in rows[:4]]
    require(clocks == [1000000, 2000000, 9000000, 9000000], f'wrong time trajectory {clocks}')
    require(not any(rows[4]), 'run executed a tick after halt')
    require(snapshot['callback'] == ([0x812345, 0x17e00, 0x12345603] if callback else [0, 0, 0]),
            'callback availability or post-commit order changed')
    require(snapshot['refresh'] == [9000000, 9000000, 1, 1, 0, 0, 0x7e, 0x7e, 8, 16],
            'refresh changed the queue or failed to publish clock/keyboard cache')
    print(f'PASS halt {diagnostic!r} commits keyboard, pack and late state; callback={callback}, '
          f'time={clocks}', flush=True)


def execute_full(run_dir, si, blob, target):
    host.GAME_DIR = str(run_dir / 'game')
    dll = run_dir / 'game/compile_real.dll'
    require(sha(dll.read_bytes()) == COMPILER_SHA, 'unreviewed offline host DLL')
    host.DLL_PATH = str(dll)
    spec = host.simspec.SimSpec.parse(str(si))
    entry = int(blob.with_suffix('.bin.entry').read_text(encoding='ascii'), 16)
    sim = host.Host(spec, blob.read_bytes(), entry, budget=10, verbose=False,
                    stub_path=str(blob) + '.stubs', seed_reset_data='seq')
    host.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
    sim.setup()
    try:
        snapshot = sim.tick(target)
        require(snapshot['reason'] == 'ok' and snapshot['alive'] and snapshot['stabilized'],
                f'{si.name}: offline archive failed to settle')
        history = spec.addr('output_history_pins')
        raw = ctypes.string_at(history, 5 * TRACE_ROW.size)
        snapshot['trace'] = list(TRACE_ROW.iter_unpack(raw))
        raw = ctypes.string_at(history + CALLBACK_OFFSET, 24)
        snapshot['callback'] = struct.unpack('<3Q', raw)
        error = spec.addr('error_buffer')
        length, = struct.unpack('<H', ctypes.string_at(error, 2))
        require(length <= 4096, f'{si.name}: invalid diagnostic length')
        snapshot['error'] = ctypes.string_at(error + 2, length).decode('utf-8')
        state = spec.addr('SIMULATION_STATE')
        queue = spec.addr('SIMULATION_KEYBOARD_COORDINATE')
        time = struct.unpack('<2Q', ctypes.string_at(state + 1022, 16))
        keys = tuple(ctypes.string_at(state + 2060, 6))
        indices = struct.unpack('<2H', ctypes.string_at(queue + 4096, 4))
        snapshot['refresh'] = time + keys + indices
    finally:
        closed = sim.close()
    require(closed == 'exited_clean', f'{si.name}: offline archive failed to quit: {closed}')
    return {field: snapshot[field] for field in ('sim_cycle', 'sim_running', 'sim_test_result',
                                                 'sim_last_command_id', 'pages', 'regions',
                                                 'trace', 'callback', 'error', 'refresh')}


def run_child(run_dir, si, blob, target):
    result = subprocess.run([sys.executable, '-X', 'utf8', '-B', __file__, '--execute-full',
                             run_dir, si, blob, str(target)], capture_output=True, text=True,
                            encoding='utf-8', timeout=40)
    require(result.returncode == 0, f'{si.name}: {result.stderr}\n{result.stdout}')
    output = result.stdout.splitlines()[-1]
    si.with_suffix('.json').write_text(output + '\n', encoding='utf-8')
    return json.loads(output)


def check_probe_mutations(run_dir, cli, work, source):
    diagnostic = 'set_error(`非法访存`)\n                halt()'.encode()
    callback = b'def on_ui_update(input:'
    for name, old, new, witness in (
            ('omit-first-halt', diagnostic, 'set_error(`非法访存`)'.encode(),
             lambda run: run['sim_cycle'] == 10 and run['trace'][4][0] == 5),
            ('ignore-screen-enable', b'if runv21n0 != 0 {', b'if U1 1 {',
             lambda run: run['trace'][1][2] == 0x123456),
            ('omit-ui-callback', callback, b'def omitted_ui_update(input:',
             lambda run: run['sim_cycle'] == 3 and run['callback'] == [0, 0, 0]),
            ('omit-late-state', LATE_STATE_WRITE, b'// omitted late state write',
             lambda run: run['trace'][3][-1] != 0x12345603)):
        require(source.count(old) == 1, f'{name}: mutation site missing or ambiguous')
        mutant = source.replace(old, new, 1)
        si, blob = compile_full(cli, work, name, mutant)
        snapshot = run_child(run_dir, si, blob, 10)
        require(witness(snapshot), f'{name}: mutation did not change its independent witness')
        try:
            check_probe(snapshot, '非法访存', True)
        except Rejected:
            print(f'PASS independent trace rejects mutation {name}', flush=True)
        else:
            raise Rejected(f'{name}: mutation survived the independent trace')


def check_archive(run_dir, cli, work):
    for artifact, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(artifact.read_bytes()) == digest, f'{artifact}: unreviewed simplexc/O2 tool')
    archive = export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    verify_native_dispatch(run_dir / 'game/Turing Complete.exe', archive.exe_sha256)
    boards = read_archived_saved_boards(run_dir, archive, PLAN_SHA256)
    root, = (board for board in boards if board.name.startswith('architecture/'))
    run = blocks(archive, archive.run_span)
    refresh = blocks(archive, archive.refresh_span)
    devices = {index: verified_device(archive, root, index) for index in run
               if component(archive.records[index])[0] in KINDS}
    for name, _, count in KINDS.values():
        require(sum(device[0] == name for device in devices.values()) == count,
                f'{name}: incomplete device family')
    check_boundaries(archive, run, refresh, devices)
    driver = work / 'run_device_effects_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_device_effects_test.cc', '-o', driver], check=True, timeout=70)
    fragments = {}
    packets = {}
    for index, device in devices.items():
        indices = (43, 45) if index == 43 else (index,)
        fragments[index], packets[index] = checked_fragment(
            archive, index, run[index], driver, work, device, indices)
    require(run[43].end < run[45].start and
            archive.source[run[43].end:run[45].start].lstrip().startswith(b'// 45 com_maker_word_4 ')
            and tuple(run).index(45) == tuple(run).index(43) + 1,
            'keyboard and its three-pin consumer must be consecutive')
    fragments[45] = b''
    print('PASS #43 and #45 emitted in one graph with all three keyboard pins', flush=True)
    check_negatives(archive, driver, work, packets)
    candidate = splice(archive.source, [(run[index].start, run[index].end, fragment)
                                        for index, fragment in fragments.items()])
    results = {}
    for name, source in (('reference', archive.source), ('candidate', candidate)):
        si, blob = compile_full(cli, work, name, source)
        results[name] = run_child(run_dir, si, blob, 4)
    require(results['reference'] == results['candidate'], 'full archive execution diverged')
    require(results['candidate']['sim_cycle'] == 4, 'full archive did not reach its target cycle')
    print('PASS full archive run to cycle 4, all mapped pages and region hashes match')
    reference = {index: run[index].body for index in devices}
    for tag, halt_records, diagnostic, callback in (
            ('halt-57', (57,), '非法访存', True),
            ('halt-75', (75,), 'halt', False),
            ('halt-70', (70,), 'Good', False),
            ('halt-75-70', (75, 70), 'Good', False)):
        results = {}
        for name, arm in (('reference', reference), ('candidate', fragments)):
            source = probe_source(archive.source, run, arm, halt_records, callback)
            si, blob = compile_full(cli, work, f'{tag}-{name}', source)
            results[name] = run_child(run_dir, si, blob, 10)
            check_probe(results[name], diagnostic, callback)
        require(results['reference'] == results['candidate'], f'{tag}: full archive probe diverged')
        print(f'PASS forced pair {tag}: original and emitted snapshots match', flush=True)
        if callback:
            check_probe_mutations(run_dir, cli, work, source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--run', type=Path)
    parser.add_argument('--cli', type=Path)
    parser.add_argument('--work', type=Path)
    parser.add_argument('--execute-full', nargs=4, metavar=('RUN', 'SI', 'BLOB', 'TARGET'))
    args = parser.parse_args()
    try:
        if args.execute_full:
            run_dir, si, blob, target = args.execute_full
            print(json.dumps(execute_full(Path(run_dir), Path(si), Path(blob), int(target)), sort_keys=True))
        else:
            if None in (args.run, args.cli, args.work):
                parser.error('--run, --cli and --work are required')
            args.work.mkdir(parents=True, exist_ok=False)
            check_archive(args.run.resolve(), args.cli.resolve(), args.work.resolve())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'FAIL {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
