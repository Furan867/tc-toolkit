#!python3
"""Benchmark a Sandbox workload in fresh SDK-controlled game processes."""

import argparse
from dataclasses import dataclass
from hashlib import sha256
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from services.bench_evidence import BenchError, setting_addresses, source_pointer, validate_ram
from services import sdk_bench_evidence as evidence
from services import sdk_session as sdk

CLOCK = 1_000_000_000_000  # mHz
_CLOCK_FIELD = struct.Struct('<Q')
_CLOCK_OFFSET = struct.calcsize('<qIqqB')
_OPTION = re.compile(r'[a-z][a-z0-9_]*')


@dataclass(frozen=True)
class Case:
    profile: Path
    source: Path | None
    ram_ids: tuple[int, ...]
    program: dict | None
    allow_initial_state_variation: bool

    def ram_path(self, memory_id):
        return self.profile / sdk.BOARD.parent / 'sandbox' / f'{memory_id}.bin'


@dataclass(frozen=True)
class Arm:
    dll: Path
    stdlib: Path
    llvm: Path
    mode: str
    options: dict

    def identity(self):
        return {'dll_sha256': sdk.digest(self.dll), 'stdlib_sha256': sdk.digest(self.stdlib),
                'llvm_sha256': sdk.digest(self.llvm), 'mode': self.mode, 'options': self.options}


def read_case(path, *, capture=False):
    spec = evidence.load(path)
    profile = (path.parent / spec['profile']).resolve(strict=True)
    sdk.verify((profile / sdk.BOARD).is_file(), f'用例缺 Sandbox 存档：{profile / sdk.BOARD}')
    source = None
    if not capture:
        sdk.verify(spec.get('expected_source'), '计时用例需要 expected_source，可先运行 capture')
        source = (path.parent / spec['expected_source']).resolve(strict=True)
        sdk.verify(source.is_file(), f'预期 SI 不是文件：{source}')
    ids = tuple(spec.get('ram_ids', ()))
    sdk.verify(all(type(i) is int and 0 < i < 1 << 63 for i in ids) and
               len(set(ids)) == len(ids), 'ram_ids 必须为不同的正 int64')
    program = spec.get('program')
    variation = spec.get('allow_initial_state_variation', False)
    sdk.verify(type(variation) is bool and (not variation or program is not None),
               '只有带取指判据的程序可以放宽整片仿真初态比较')
    if program is not None:
        sdk.verify(set(program) == {'ram_id', 'pc_offset', 'instruction_offset',
                                   'pc_mask', 'pc_scale'} and
                   all(type(n) is int and n >= 0 for n in program.values()) and
                   program['ram_id'] in ids and program['pc_scale'] > 0 and
                   program['pc_mask'] > 0, 'program 需要完整的 RAM 与取指绑定')
    case = Case(profile, source, ids, program, variation)
    for memory_id in ids:
        sdk.verify(case.ram_path(memory_id).is_file(), f'缺 RAM 镜像：{case.ram_path(memory_id)}')
    return case


def read_arm(path):
    spec = evidence.load(path)
    dll, stdlib, llvm = ((path.parent / spec[name]).resolve(strict=True)
                        for name in ('dll', 'stdlib', 'llvm'))
    mode = spec['compiler']
    sdk.verify(mode in ('ref', 'ours'), 'compiler 必须是 ref 或 ours')
    options = spec.get('options', {})
    reserved = {'compiler', 'toolkit_root', 'stdlib', 'rewrite'}
    sdk.verify(isinstance(options, dict) and all(
        _OPTION.fullmatch(k) and k not in reserved and v in ('on', 'off')
        for k, v in options.items()), 'options 只允许 on/off 的编译选项，不得覆盖隔离配置')
    sdk.verify(b'TC_COMPILE_INI\0' in dll.read_bytes(),
               f'{dll} 不支持私有 INI，须由本仓库当前源码重新构建 hook')
    return Arm(dll, stdlib, llvm, mode, options)


def _ini(arm, runtime, mode):
    settings = {'toolkit_root': str(runtime), 'compiler': mode, 'stdlib': 'on',
                'rewrite': 'off', 'circuit_opt': 'on'} | arm.options
    body = ''.join(f'{key} = {value}\n' for key, value in settings.items())
    return ('[opt]\n' + body).encode('mbcs')


def _board_clock(path):
    from cramjam import snappy

    payload = path.read_bytes()
    sdk.verify(payload[:1] == b'\x10', f'只支持 v16 存档：{path}')
    data = bytearray(snappy.decompress_raw(payload[1:]))
    sdk.verify(len(data) >= _CLOCK_OFFSET + _CLOCK_FIELD.size, f'存档头不完整：{path}')
    _CLOCK_FIELD.pack_into(data, _CLOCK_OFFSET, CLOCK)
    path.write_bytes(payload[:1] + bytes(snappy.compress_raw(data)))


def _enum_address(source, enum, member, pointer):
    match = re.search(rb'^type ' + enum + rb' Enum\[([^\r\n\]]+)\]', source, re.M)
    sdk.verify(match, f'实际 SI 缺 {enum!r}')
    names = [name.strip() for name in match[1].split(b',')]
    sdk.verify(names.count(member) == 1, f'实际 SI 缺唯一枚举成员 {member!r}')
    return source_pointer(source, pointer) + 8 * names.index(member)


def _measure(case, args, output, process, pid, game, log, commands, source):
    from libs import winmem
    from services.sim_frequency import read_hz

    base, module = winmem.find_module(pid, sdk.GAME_EXE)
    sdk.verify(base and Path(module).resolve() == (game / sdk.GAME_EXE).resolve(),
               '读取目标不是本轮私有游戏')
    cycle_addr, running_addr = setting_addresses(source)
    clock_addr = _enum_address(source, b'CommandIndex', b'ctl_cycle_speed_ms', 'commands')
    state = source_pointer(source, '#SIMULATION_STATE')
    size = re.search(rb'memory_clear\(#SIMULATION_STATE, (\d+)\)', source)
    sdk.verify(size and 0 < int(size[1]) <= 10_240_000, '实际 SI 无有效的仿真状态大小')
    state_size = int(size[1])
    program = case.program
    if program:
        sdk.verify(max(program['pc_offset'], program['instruction_offset']) + 4 <= state_size,
                   '取指观察偏移超出本次仿真状态')
    images = {memory_id: case.ram_path(memory_id).read_bytes() for memory_id in case.ram_ids}
    handle = winmem.open_process(pid)
    sdk.verify(handle, '无法只读打开本轮私有游戏')
    actions = []

    def control(name):
        actions.append(sdk.control(process, log, commands, name, len(actions)))
        evidence.save(output / 'actions.json', actions)

    def read(address, count):
        data = winmem.rpm(handle, address, count)
        sdk.verify(data is not None and len(data) == count, f'无法读取 {address:#x} 的 {count} 字节')
        return data

    def integer(address):
        return int.from_bytes(read(address, 8), 'little', signed=True)

    def activity():
        data = read(state, state_size)
        value = {'state_sha256': sha256(data).hexdigest()}
        if program:
            pc, instruction = program['pc_offset'], program['instruction_offset']
            value.update(pc_byte_address=(int.from_bytes(data[pc:pc + 4], 'little') *
                                          program['pc_scale']) & program['pc_mask'],
                         fetched_word=int.from_bytes(data[instruction:instruction + 4], 'little'))
        return value

    def cold_state():
        return {'cycle': integer(cycle_addr), 'running': integer(running_addr),
                'activity': activity(), 'ram': {str(memory_id): {
                    'bytes': validate_ram(source, memory_id, image, read),
                    'sha256': sha256(image).hexdigest(),
                } for memory_id, image in images.items()}}

    try:
        initial = cold_state()
        evidence.save(output / 'initial.json', initial)
        sdk.verify(initial['cycle'] == -1 and initial['running'] == 0, '板不是冷启动状态')
        control('run')
        time.sleep(.5)
        origin = time.perf_counter()
        samples = []
        for slot in range(args.warmup + args.seconds + 1):
            time.sleep(max(0, origin + slot - time.perf_counter()))
            before = time.perf_counter()
            cycle = integer(cycle_addr)
            after = time.perf_counter()
            samples.append({'slot': slot, 't': (before + after) / 2 - origin, 'cycle': cycle,
                            'hz': read_hz(handle, base), 'running': integer(running_addr),
                            'speed_millihz': integer(clock_addr), 'activity': activity()})
            evidence.save(output / 'samples.json', samples)
            sdk.verify(samples[-1]['running'] == 1 and samples[-1]['speed_millihz'] == CLOCK and
                       (slot == 0 or samples[-2]['cycle'] < cycle), '仿真停顿或时钟设置错误')
        result = evidence.sample_summary(samples, args.warmup, args.seconds, CLOCK)
        if program:
            observations = [row['activity'] for row in samples[args.warmup:]]
            for _ in range(25):
                observations.append(activity())
                time.sleep(.003)
            evidence.save(output / 'program.json', observations)
            evidence.program_matches(observations, images[program['ram_id']])
        control('pause')
        time.sleep(.35)
        control('paused')
        if images:
            live = {}
            for memory_id, image in images.items():
                reset = read(source_pointer(source, f'#RESET_DATA_{memory_id}'), len(image))
                sdk.verify(reset == image, f'{memory_id} 的复位镜像在运行中改变')
                active = read(source_pointer(source, f'#DATA_{memory_id}'), len(image))
                live[str(memory_id)] = sha256(active).hexdigest()
            evidence.save(output / 'active-ram.json', live)
        control('reset')
        time.sleep(.35)
        control('reset-cycle')
        evidence.validate_controls(actions)
        reset = cold_state()
        evidence.save(output / 'post-reset.json', reset)
        sdk.verify(reset['cycle'] == -1 and reset['running'] == 0 and
                   (not program or reset['activity']['pc_byte_address'] ==
                    initial['activity']['pc_byte_address']), 'SDK 复位未回到初始拍或 PC')
        return result
    finally:
        winmem.k32.CloseHandle(handle)


def _trial(case, arm, args, stage, output, expected, suite):
    import pywintypes

    capture, commands, runtime = output / 'capture', stage / 'commands', output / 'runtime'
    manifest = runtime / 'tmp/hook/manifest.tsv'
    stdlib = runtime / 'simplexc/corpus/stdlib_prefix.si'
    private_ini = stage / 'opt.ini'
    for path in (capture, commands, manifest.parent, runtime / 'tmp/opt', stdlib.parent):
        path.mkdir(parents=True)
    sdk.verify(len(str(manifest.parent).encode('mbcs')) < 220 and len(str(private_ini)) < 240,
               'Windows 原生捕获路径过长，请缩短 --output 或临时目录')
    shutil.copyfile(arm.stdlib, stdlib)
    reference = _ini(arm, runtime, 'ref')
    pending = _ini(arm, runtime, arm.mode)
    private_ini.write_bytes(reference)
    for name, data in (('reference.ini', reference), ('board.ini', pending)):
        (output / name).write_bytes(data)
    game = stage / 'game'
    sdk.stage_game(
        args.game, game, loader=args.loader, compiler=arm.dll, llvm=arm.llvm,
        driver=args.native / 'tc_resident_board_driver.dll',
        enter_board=args.native / 'tc_enter_board.dll',
        recorder=args.native / 'tc_bench_probe.dll',
    )
    profile = stage / sdk.PROFILE
    shutil.copytree(case.profile, profile)
    copied_profile = _profile_hashes(profile)
    sdk.verify(copied_profile == suite['profile'], '私有存档素材与预登记文件不符')
    board = profile / sdk.BOARD
    _board_clock(board)
    shutil.copyfile(board, output / 'staged-circuit.data')
    identity = arm.identity()
    for file_name, key in (('compile.dll', 'dll_sha256'), ('LLVM-C.dll', 'llvm_sha256')):
        sdk.verify(sdk.digest(game / file_name) == identity[key], f'暂存的 {file_name} 摘要不符')
    sdk.verify(sdk.digest(stdlib) == identity['stdlib_sha256'], '暂存的标准库摘要不符')
    evidence.save(output / 'inputs.json', {'arm': identity, 'staged_board': sdk.digest(board),
                                          'profile': copied_profile})
    sdk.require_closed()
    env = sdk.private_env(stage, capture, commands) | {'TC_COMPILE_INI': str(private_ini)}
    log = game / 'tc-modloader-data/loader.log'
    try:
        with sdk.private_process(game, env) as (process, pid):
            print(f'{output.name}: PID {pid}', flush=True)
            ready = sdk.await_result(
                process, log, lambda text: text if 'stage 0 candidate' in text else None,
            )
            sdk.verify(f'Save isolation applied: {profile}' in ready and
                       'pressed stage 0' not in ready, '未隔离存档或过早进入 Sandbox')
            startup = evidence.manifest_rows(manifest)
            sdk.verify(startup and all(row['impl'] == 'ref' for row in startup), '启动未走原厂编译器')
            incoming = private_ini.with_suffix('.next')
            incoming.write_bytes(pending)
            incoming.replace(private_ini)
            evidence.save(output / 'startup.json', {'pid': pid, 'rows': startup})

            def adoption(text):
                visit = ('1', 'sandbox', str(pid))
                if not any(row[:3] == visit for row in sdk.VISIT.findall(text)):
                    return None
                jits = sdk.snapshot(capture)[1]
                if not jits:
                    return None
                return evidence.match_adoption(
                    manifest, startup, jits[-1], pid, expected, arm.mode,
                )

            source, proof = sdk.await_result(process, log, adoption, timeout=30)
            (output / 'board.si').write_bytes(source)
            evidence.save(output / 'adoption.json', proof)
            if expected is None:
                evidence.save(output / 'result.json', {'status': 'captured', 'pid': pid})
                return
            result = _measure(case, args, output, process, pid, game, log, commands, source)
            sdk.verify(proof['marker'] == sdk.snapshot(capture)[1][-1].name and
                       proof['manifest_row'] == evidence.manifest_rows(manifest)[-1],
                       '计时期间游戏切换了编译产物')
        final_board = sdk.digest(board)
        inputs = evidence.load(output / 'inputs.json')
        if final_board != inputs['staged_board']:
            shutil.copyfile(board, output / 'saved-circuit.data')
        evidence.save(output / 'result.json', result | {'status': 'ok', 'pid': pid})
        print(f"{output.name}: {result['cycle_hz'] / 1e6:.3f} Mtick/s", flush=True)
    except pywintypes.error as problem:
        raise RuntimeError(f'私有游戏进程失败：{problem}') from problem
    finally:
        if log.is_file():
            shutil.copyfile(log, output / 'loader.log')


def _profile_hashes(profile):
    return {p.relative_to(profile).as_posix(): sdk.digest(p)
            for p in sorted(profile.rglob('*')) if p.is_file()}


def run(args):
    from tools.resident_board_control import audit

    for name in ('game', 'loader', 'native'):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    sdk.verify(args.warmup >= 0 and args.seconds >= 2 and args.blocks >= 1,
               '要求热身 ≥ 0 秒、计时 ≥ 2 秒、区块数 ≥ 1')
    capturing = args.command == 'capture'
    case = read_case(args.case, capture=capturing)
    arms = {'A': read_arm(args.a)}
    sdk.verify(not capturing or arms['A'].mode == 'ref', '取证请使用原厂 ref 配置')
    if args.b:
        arms['B'] = read_arm(args.b)
    sdk.verify(args.blocks == 1 or args.b, '多区块需要 A 和 B')
    root = args.output.resolve()
    sdk.verify(not root.is_relative_to(case.profile), '输出目录不能在用例 profile 内')
    expected = None if case.source is None else case.source.read_bytes()
    suite = {'version': 1, 'game': sdk.PINNED, 'profile': _profile_hashes(case.profile),
             'sdk': {name: sdk.digest(directory / name) for directory, names in (
                 (args.loader, ('tc-loader.dll', 'tcmod-cli.exe')),
                 (args.native, ('tc_resident_board_driver.dll', 'tc_enter_board.dll',
                                'tc_bench_probe.dll')),
             ) for name in names},
             'arms': {name: arm.identity() for name, arm in arms.items()},
             'warmup': args.warmup, 'seconds': args.seconds, 'clock_millihz': CLOCK,
             'ram_ids': case.ram_ids, 'program': case.program,
             'expected_sha256': None if expected is None else sha256(expected).hexdigest(),
             'allow_initial_state_variation': case.allow_initial_state_variation,
             'sequence': audit.arm_order(args.blocks) if args.b else ['A']}
    with sdk.controller_lock('sdk-benchmark'):
        sdk.require_closed()
        root.mkdir(parents=True)
        if expected is not None:
            (root / 'expected.si').write_bytes(expected)
        if case.program:
            shutil.copyfile(case.ram_path(case.program['ram_id']), root / 'program.bin')
        evidence.save(root / 'suite.json', suite)
        for index, arm in enumerate(suite['sequence'], 1):
            output = root / audit.trial_name(index, arm)
            output.mkdir()
            try:
                with tempfile.TemporaryDirectory(prefix='tc-bench-') as directory:
                    _trial(case, arms[arm], args, Path(directory), output, expected, suite)
            except (OSError, RuntimeError, ValueError, BenchError, KeyError,
                    subprocess.SubprocessError) as problem:
                evidence.save(output / 'failure.json', {
                    'status': 'failed', 'reason': str(problem),
                })
                raise
        if capturing:
            print(root / audit.trial_name(1, 'A') / 'board.si')
            return
        summary = audit.summarize(root)
        evidence.save(root / 'summary.json', summary)
    print(root / 'summary.json')


def main():
    from tools.resident_board_control import audit

    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    live = sub.add_parser('run', help='run one trial, or alternating ABBA/BAAB blocks')
    capture = sub.add_parser('capture', help='collect an unscored reference SI and matching JIT')
    for command in (live, capture):
        for name in ('case', 'game', 'loader', 'native', 'a', 'output'):
            command.add_argument('--' + name, type=Path, required=True)
    live.add_argument('--b', type=Path)
    live.add_argument('--warmup', type=int, default=5)
    live.add_argument('--seconds', type=int, default=7)
    live.add_argument('--blocks', type=int, default=1)
    capture.set_defaults(b=None, warmup=0, seconds=2, blocks=1)
    offline = sub.add_parser('audit', help='recheck raw evidence without the game')
    offline.add_argument('directory', type=Path)
    args = parser.parse_args()
    try:
        if args.command in ('run', 'capture'):
            run(args)
        else:
            import json
            print(json.dumps(audit.summarize(args.directory), indent=2, allow_nan=False))
    except (OSError, RuntimeError, ValueError, BenchError, KeyError, subprocess.SubprocessError,
            ImportError) as problem:
        parser.exit(1, f'{problem}\n')


if __name__ == '__main__':
    main()
