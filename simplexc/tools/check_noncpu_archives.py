#!python3
"""Replay archived rand-1 and byte_lsr boards with a supplied simplexc CLI."""

import argparse
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from threading import Condition, Event

ROOT = Path(__file__).resolve().parents[2]
RAND_TOOLS = ROOT / 'tools/noncpu_rand'
sys.path[:0] = [str(ROOT), str(RAND_TOOLS)]
from evidence import digest, inspect_first_visit, load, load_fixture, require
from phase import read_layout

DLL_SHA = '95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec'
SHIFT_SHA = '428e067015c8db1dfa729a8dee25223ad5a46c61f70c6d4ba66d522b0037e805'
SHIFT_WIN = 2048
RESET_CYCLE = (1 << 64) - 1
TIMEOUT = 3


def emit(**record):
    print(json.dumps(record, sort_keys=True), flush=True)


def log_command(command, stem, stdout_suffix):
    command = [str(arg) for arg in command]
    stem.with_suffix('.command.json').write_text(json.dumps(command) + '\n',
                                                encoding='utf-8')
    out, err = stem.with_suffix(stdout_suffix), stem.with_suffix('.stderr')
    with out.open('wb') as stdout, err.open('wb') as stderr:
        result = subprocess.run(command, cwd=ROOT, stdout=stdout,
                                stderr=stderr, timeout=30)
    require(result.returncode == 0,
            f'exit {result.returncode}: see {out} and {err}')
    return out, err


def identity(path):
    return {'path': str(path), 'sha256': digest(path)}


def compile_board(args, source, work, flags):
    blob = work / 'board.bin'
    _, diagnostics = log_command(
        [args.cli, '--src', source, '--stdlib', args.stdlib, '--objs-dir',
         args.objs_dir, '--out', blob, '--verbose', *flags],
        work / 'compile', '.stdout')
    entry = blob.with_suffix('.bin.entry')
    stubs = blob.with_suffix('.bin.stubs')
    prefixes = ('[exclusive-buses]', '[division-demand]', '[multiply-demand]',
                '[cli] bit broadcast')
    lines = diagnostics.read_text(encoding='utf-8').splitlines()
    report = [line for line in lines if line.startswith(prefixes)]
    return blob, int(entry.read_text(encoding='ascii'), 16), stubs, {
        'blob': identity(blob),
        'entry': identity(entry),
        'stubs': identity(stubs),
        'diagnostics': report,
    }


class OfflineCommands:
    def __init__(self, host, sim):
        self.sim = sim
        self.host = host
        self.idle = Condition()
        self.idle_command = None
        self.boundary = Event()
        self.release_boundary = Event()
        self.boundary_cycle = None
        commands = self

        class Detours(host.Detours):
            def _filetime(self, ptr, *args):
                target = commands.boundary_cycle
                if (target is not None and commands.setting('sim_running') == 1
                        and commands.setting('sim_cycle') == target
                        and not commands.boundary.is_set()):
                    commands.boundary.set()
                    commands.release_boundary.wait(TIMEOUT)
                return super()._filetime(ptr, *args)

            def _sleep(self, ms, *args):
                if commands.setting('sim_running') == 0:
                    command = commands.setting('sim_last_command_id')
                    with commands.idle:
                        if commands.idle_command != command:
                            commands.idle_command = command
                            commands.idle.notify_all()
                return super()._sleep(ms, *args)

        sim.detours = Detours()

    def setting(self, key):
        return self.host.rd_u64(self.sim.state + self.sim.ST[key] * 8)

    def send(self, name, target=None):
        sim = self.sim
        if target is not None:
            address = sim.state + sim.ST['sim_target_cycle'] * 8
            self.host.wr_u64(address, target)
        command = sim.cmd_block + sim.CTL['ctl_command'] * 8
        command_id = sim.cmd_block + sim.CTL['ctl_command_id'] * 8
        self.host.wr_u64(command, sim.CMDV[name])
        sim.cmd_id += 1
        self.host.wr_u64(command_id, sim.cmd_id)

    def wait_idle(self, cycle, result=0, target=None):
        command_id = self.sim.cmd_id
        with self.idle:
            reached = self.idle.wait_for(
                lambda: self.idle_command == command_id, timeout=TIMEOUT)
            require(reached and self.sim.alive(),
                    f'command {command_id}: offline guest did not reach idle')
        want = {'sim_last_command_id': command_id, 'sim_cycle': cycle,
                'sim_running': 0, 'sim_test_result': result,
                'sim_short_circuit_component_id_1': 0,
                'sim_short_circuit_component_id_2': 0}
        if target is not None:
            want['sim_target_cycle'] = target
        actual = {name: self.setting(name) for name in want}
        require(actual == want, f'command commit differs: {actual} != {want}')
        return actual


def rand_replay(commands, source, expected):
    size, slots = read_layout(source)
    base = commands.sim.spec.addr('SIMULATION_STATE')

    def values():
        raw = ctypes.string_at(base, size)
        result = {}
        for name, offset in slots.items():
            width = 1 if name.startswith('boot_') else 4
            result[name] = int.from_bytes(raw[offset:offset + width], 'little')
        return result

    def replay(run_name, targets):
        reset_commit = commands.wait_idle(RESET_CYCLE)
        first = expected['0']
        stale = {'visible': first['visible'], 'feedback': first['word_state']}
        reset = {**dict.fromkeys(slots, 0), **stale}
        actual = values()
        emit(phase='reset', run=run_name, commit=reset_commit,
             actual=actual, expected=reset)
        require(actual == reset, f'rand-1 {run_name}: reset state differs')
        prior_word, prior_boot = 0, 0
        for target in targets:
            commands.boundary.clear()
            commands.release_boundary.clear()
            commands.boundary_cycle = target
            commands.send('run', target)
            context = f'rand-1 {run_name} target {target}'
            require(commands.boundary.wait(TIMEOUT),
                    f'{context}: missed pre-refresh boundary')
            before = values()
            commands.release_boundary.set()
            run_commit = commands.wait_idle(target, target=target)
            automatic = values()
            commands.send('refresh')
            refresh_commit = commands.wait_idle(target, target=target)
            refreshed = values()
            want = expected[str(target)]
            committed = {'word_memory': want['word_state'],
                         'boot_memory': want['boot_state'],
                         'word_cache': prior_word, 'boot_cache': prior_boot}
            wires = {'visible': want['visible'],
                     'feedback': want['word_state']}
            expected_before = committed | stale
            expected_after = committed | wires
            emit(phase='tick', run=run_name, target=target,
                 before_refresh=before, after_automatic_refresh=automatic,
                 after_explicit_refresh=refreshed, run_commit=run_commit,
                 refresh_commit=refresh_commit,
                 expected_before=expected_before, expected_after=expected_after)
            require(before == expected_before
                    and automatic == refreshed == expected_after,
                    f'{context}: feedback or refresh differs')
            prior_word, prior_boot = want['word_state'], want['boot_state']
            stale = wires

    emit(phase='layout', slots=slots, state_bytes=size)
    replay('startup', range(4))
    commands.send('mode_reset')
    replay('explicit', (0,))


def shift_replay(commands):
    spec = commands.sim.spec
    replay = spec.addr('input_replay')
    state = spec.addr('SIMULATION_STATE')

    def verify(target, cycle, result):
        commit = commands.wait_idle(cycle, result, target=target)
        value = cycle
        value ^= value << 6
        value ^= value >> 5
        value ^= value << 7
        byte, shift = value & 255, (value >> 8) & 7
        want = {'input': byte, 'shift': shift, 'active': 1,
                'output': byte >> shift}
        # The archived refresh stores the active output at 306/307.
        active, output = ctypes.string_at(state + 306, 2)
        actual = {'input': commands.host.rd_u64(replay),
                  'shift': commands.host.rd_u64(replay + 8),
                  'active': active, 'output': output}
        emit(phase='shift', target=target, commit=commit,
             actual=actual, expected=want)
        require(actual == want,
                f'byte_lsr {cycle}: replay or refreshed output differs')
        return shift

    commands.wait_idle(RESET_CYCLE)
    shifts = set()
    for target in range(8):
        commands.send('run', target)
        shifts.add(verify(target, target, 0))
    missing = set(range(8)) - shifts
    require(not missing, f'byte_lsr: missing shifts: {sorted(missing)}')
    # The level must stop itself at the first win and publish the final output.
    for target in (SHIFT_WIN + 1, SHIFT_WIN + 2):
        commands.send('run', target)
        verify(target, SHIFT_WIN, 1)
    emit(phase='coverage', shifts=sorted(shifts), first_win=SHIFT_WIN)


def replay_child(board, source, blob_path, entry_text, stubs, expected_path):
    from simplexc.tools.host import host

    blob = Path(blob_path).read_bytes()
    stubs = stubs or None
    entry = int(entry_text)
    if stubs is None:
        # The recorder saves raw JIT code. Host expects the compiler header.
        blob = (len(blob) + 8).to_bytes(8, 'little') + blob
    header = len(blob) | ((1 << 62) if stubs else 0)
    require(int.from_bytes(blob[:8], 'little') == header
            and 0 <= entry < len(blob) - 8,
            f'invalid product header or entry: {blob_path}')
    spec = host.simspec.SimSpec.parse(source)
    sim = host.Host(spec, blob, entry, budget=TIMEOUT, verbose=False,
                    stub_path=stubs)
    commands = OfflineCommands(host, sim)
    host.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
    sim.setup()
    try:
        if board == 'rand-1':
            expected = load(Path(expected_path))['checkpoints']
            rand_replay(commands, Path(source), expected)
        else:
            shift_replay(commands)
    finally:
        commands.release_boundary.set()
        close = sim.close()
        emit(phase='close', status=close)
    require(close == 'exited_clean', f'offline guest exited with {close}')


def check_boards(args):
    host_dll = args.host_dll
    require(host_dll.name == 'compile_real.dll'
            and digest(host_dll) == DLL_SHA,
            f'wrong offline reference compiler: {host_dll}')
    # Without this marker the host would fall back to Steam discovery.
    require((host_dll.parent / 'Turing Complete.exe').is_file(),
            f'host would fall back to Steam discovery: {host_dll.parent}')
    os.environ['TC_GAME_DIR'] = str(host_dll.parent)
    components, _, _ = load_fixture(args.rand_fixture)
    visit = inspect_first_visit(args.rand_archive, components)
    rand_source = args.rand_archive / 'capture/compile-000001.si'
    rand_jit = args.rand_archive / 'capture/jit-000001.bin'
    shift_source = ROOT / 'simplexc/corpus/src/133.si'
    require(digest(shift_source) == SHIFT_SHA,
            f'byte_lsr SI changed: {shift_source}')
    args.work.mkdir(parents=True)
    expected_path = args.rand_fixture / 'expected.json'
    toolchain = [args.cli, args.cli.with_name('LLVM-C.dll'), args.stdlib,
                 args.objs_dir / 'entry_shim.o', args.objs_dir / 'rt_min.o',
                 host_dll]
    result = {
        'toolchain': [identity(path) for path in toolchain],
        'flags': args.flag,
        'cwd': str(ROOT),
        'rand_oracle': identity(expected_path),
        'boards': {},
    }

    def run_arm(board, source, work, blob, entry, stubs):
        command = [sys.executable, '-B', '-X', 'utf8', __file__, '_replay',
                   board, source, blob, entry, stubs or '', expected_path]
        trace, _ = log_command(command, work / 'host', '.jsonl')
        return trace

    for board, source in (('rand-1', rand_source), ('byte_lsr', shift_source)):
        arms = {}
        if board == 'rand-1':
            work = args.work / board / 'reference'
            work.mkdir(parents=True)
            trace = run_arm(board, source, work, rand_jit, visit['entry'],
                            None)
            arms['reference'] = {**visit, 'blob': identity(rand_jit),
                                 'trace': identity(trace)}
        for name, flags in (('baseline', []), ('candidate', args.flag)):
            work = args.work / board / name
            work.mkdir(parents=True)
            blob, entry, stubs, report = compile_board(args, source, work,
                                                       flags)
            trace = run_arm(board, source, work, blob, entry, stubs)
            arms[name] = {**report, 'trace': identity(trace)}
            reference = 'reference' if board == 'rand-1' else 'baseline'
            require(arms[name]['trace']['sha256']
                    == arms[reference]['trace']['sha256'],
                    f'{board} {name}: semantic trace differs, see {trace}')
        changed = (arms['baseline']['blob']['sha256']
                   != arms['candidate']['blob']['sha256'])
        result['boards'][board] = {'source': identity(source), 'arms': arms,
                                   'blob_changed': changed}
        emit(board=board, result='pass', blob_changed=changed,
             diagnostics=arms['candidate']['diagnostics'])
    (args.work / 'result.json').write_text(json.dumps(result, indent=2) + '\n',
                                          encoding='utf-8')


def main():
    if sys.argv[1:2] == ['_replay']:
        replay_child(*sys.argv[2:])
        return
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('cli', 'rand-archive', 'rand-fixture', 'host-dll', 'work'):
        parser.add_argument(f'--{option}', required=True, type=Path)
    parser.add_argument('--stdlib', type=Path,
                        default=ROOT / 'simplexc/corpus/stdlib_prefix.si')
    parser.add_argument('--objs-dir', type=Path,
                        help='defaults to objs beside the CLI')
    parser.add_argument('--flag', action='append', default=[],
                        metavar='--SWITCH',
                        help='repeat as --flag=--exclusive-buses')
    args = parser.parse_args()
    path_fields = ('cli', 'rand_archive', 'rand_fixture', 'host_dll', 'work',
                   'stdlib')
    for name in path_fields:
        setattr(args, name, getattr(args, name).resolve())
    args.objs_dir = (args.objs_dir or args.cli.parent / 'objs').resolve()
    if not all(re.fullmatch(r'--[a-z][a-z0-9-]*', flag) for flag in args.flag):
        parser.error('each --flag must be a standalone CLI switch')
    check_boards(args)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, RuntimeError,
            subprocess.TimeoutExpired) as exc:
        sys.exit(f'FAIL non-CPU replay: {exc}')
