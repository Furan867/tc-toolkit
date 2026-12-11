#!python3
"""Compare prebuilt CPU-circuit products in the native offline host, not the game."""

import argparse
import ctypes
from hashlib import file_digest, sha256
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import time

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from simplexc.tools.host.commands import OfflineCommands, RESET_CYCLE

_CHUNK = 1 << 20
_CHECKPOINTS = (*range(16), 63, 1023, 8191, 65535, 262143)
_NO_FREE = 1 << 62
_REFERENCE_SHA = '95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec'


def _require(condition, message):
    if not condition:
        raise RuntimeError(message)


def _json(path):
    return json.loads(path.read_text(encoding='utf-8'))


def _write(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def _emit(**value):
    print(json.dumps(value), flush=True)


def _digest(path):
    with Path(path).open('rb') as stream:
        return file_digest(stream, 'sha256').hexdigest()


def _file(path):
    path = path.resolve(strict=True)
    return {'path': str(path), 'sha256': _digest(path)}


def _unchanged(file):
    path = Path(file['path'])
    _require(_digest(path) == file['sha256'], f'输入摘要改变：{path}')
    return path


def _product(path):
    files = {'blob': _file(path), 'entry': _file(Path(f'{path}.entry'))}
    with path.open('rb') as stream:
        header = int.from_bytes(stream.read(8), 'little')
    if header & _NO_FREE:
        files['stubs'] = _file(Path(f'{path}.stubs'))
    return files


def _affinity(cpu):
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    get_mask = kernel.GetProcessAffinityMask
    get_mask.argtypes = (ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t),
                         ctypes.POINTER(ctypes.c_size_t))
    set_mask = kernel.SetProcessAffinityMask
    set_mask.argtypes = (ctypes.c_void_p, ctypes.c_size_t)
    mask, system = ctypes.c_size_t(), ctypes.c_size_t()
    if cpu is not None and not set_mask(-1, 1 << cpu):
        raise ctypes.WinError(ctypes.get_last_error())
    if not get_mask(-1, ctypes.byref(mask), ctypes.byref(system)):
        raise ctypes.WinError(ctypes.get_last_error())
    _require(cpu is None or mask.value == 1 << cpu, f'处理器亲和性未生效：{mask.value:#x}')
    return mask.value


def _chunks(size):
    return ((offset, min(_CHUNK, size - offset)) for offset in range(0, size, _CHUNK))


def _region_digest(address, size):
    digest = sha256()
    for offset, count in _chunks(size):
        digest.update(ctypes.string_at(address + offset, count))
    return digest.hexdigest()


def _image_digest(image, offset, size):
    digest = sha256()
    for _, count in _chunks(offset):
        digest.update(bytes(count))
    digest.update(image)
    for _, count in _chunks(size - offset - len(image)):
        digest.update(bytes(count))
    return digest.hexdigest()


class TimedCommands(OfflineCommands):
    def __init__(self, host, sim):
        super().__init__(host, sim, timeout=15)
        begin, end = {}, {}
        commands = self

        class TimedDetours(type(sim.detours)):
            def _filetime(self, ptr, *args):
                if commands.setting('sim_running') == 1:
                    command_id = commands.setting('sim_last_command_id')
                    if command_id not in begin:
                        begin[command_id] = time.perf_counter_ns()
                return super()._filetime(ptr, *args)

            def _sleep(self, ms, *args):
                if commands.setting('sim_running') == 0:
                    command_id = commands.setting('sim_last_command_id')
                    if command_id not in end:
                        end[command_id] = time.perf_counter_ns()
                return super()._sleep(ms, *args)

        self.begin, self.end = begin, end
        sim.detours = TimedDetours()

    def advance(self, target):
        self.send('run', target)
        return self.wait_idle(target, target=target)

    def duration(self):
        duration = self.end[self.sim.cmd_id] - self.begin[self.sim.cmd_id]
        _require(duration > 0, '回放耗时无效')
        return duration


def _replay(plan, product, task):
    from simplexc.tools.host import host

    source = _unchanged(plan['source'])
    files = {key: _unchanged(file) for key, file in plan['products'][product].items()}
    blob = files['blob'].read_bytes()
    entry = int(files['entry'].read_text(encoding='ascii'), 16)
    _require(int.from_bytes(blob[:8], 'little') & ~_NO_FREE == len(blob) and
             0 <= entry < len(blob) - 8, f'blob 头或入口无效：{files["blob"]}')
    spec = host.simspec.SimSpec.parse(source)
    images = {key: _unchanged(file).read_bytes() for key, file in plan['ram'].items()}
    _require(all(any(image) for image in images.values()), 'RAM 镜像为空或全零')
    ram = {}
    for reset, start, size in spec.reset_data_blocks:
        if not reset.startswith('RESET_DATA_'):
            continue
        key = reset.removeprefix('RESET_DATA_')
        active = spec.addr(f'DATA_{key}')
        offset = spec.addr(reset) - start
        _require(active is not None and 0 <= offset < size and
                 len(images.get(key, b'')) <= size - offset, f'无法绑定复位/活动 RAM：{key}')
        ram[key] = (start, active - offset, offset, size)
    _require(images.keys() <= ram.keys(), '镜像 ID 不属于这份 SI 的复位和活动 RAM')

    class ReplayHost(host.Host):
        def _seed_reset_data(self):
            for key, (start, active, offset, size) in ram.items():
                for address in (start, active):
                    _require(any(lo <= address and address + size <= lo + length
                                 for lo, length in self.regions), f'RAM 未完整映射：{key}')
                if key in images:
                    image = images[key]
                    ctypes.memmove(start + offset, image, len(image))

        def _snapshot_baseline(self):
            # The committed-state checks below do not use the host's full snapshot.
            pass

    sim = ReplayHost(spec, blob, entry, budget=15, verbose=False, stub_path=files.get('stubs'))
    commands = TimedCommands(host, sim)
    host.install_veh(lambda: sim.code_alloc, lambda: sim.dll_base)
    sim.setup()
    try:
        _observe(commands, plan, task, ram, images)
    finally:
        close = sim.close()
        _emit(phase='close', status=close)
    _require(close == 'exited_clean', '回放宿主未正常退出')


def _observe(commands, plan, task, ram, images):
    sim = commands.sim
    state = sim.spec.addr('SIMULATION_STATE')
    bounds = {hi for lo, hi in sim.spec.ranges if lo == state and hi > lo}
    registers = sim.spec.addr(f"DATA_{plan['registers_id']}")
    fetch = plan['fetch_offset']
    _require(len(bounds) == 1 and fetch + 4 <= next(iter(bounds)) - state,
             '取指偏移不在仿真状态范围内')
    _require(registers is not None and any(lo <= registers and registers + 256 <= lo + length
                                          for lo, length in sim.regions), '寄存器区未完整映射')
    state_size = bounds.pop() - state
    expected = {key: _image_digest(images.get(key, b''), offset, size)
                for key, (_, _, offset, size) in ram.items()}

    def snapshot():
        return {'state': _region_digest(state, state_size),
                'registers': ctypes.string_at(registers, 256).hex(),
                'fetch': ctypes.string_at(state + fetch, 4).hex()}

    def memory():
        return {key: {'reset': _region_digest(start, size), 'active': _region_digest(active, size)}
                for key, (start, active, _, size) in ram.items()}

    def check_reset():
        actual = memory()
        for key, digest in expected.items():
            _require(actual[key] == {'reset': digest, 'active': digest}, f'完整 RAM 复位不符：{key}')
        return actual

    commands.wait_idle(RESET_CYCLE)
    initial = snapshot()
    _emit(phase='reset', ram=check_reset(), **initial)
    if task == 'semantic':
        snapshots = []
        for cycle in _CHECKPOINTS:
            commit = commands.advance(cycle)
            snapshots.append(snapshot())
            _emit(phase='checkpoint', commit=commit, **snapshots[-1])
        _require(len({row['fetch'] for row in snapshots[:16]} - {'00000000'}) >= 3 and
                 any(row['registers'] != initial['registers'] for row in snapshots) and
                 len({row['state'] for row in snapshots[-4:]}) >= 3,
                 '没有持续的 CPU 取指、寄存器或状态活动')
        _emit(phase='final-ram', ram=memory())
        commands.send('mode_reset')
        commands.wait_idle(RESET_CYCLE)
        _emit(phase='explicit-reset', ram=check_reset(), **snapshot())
    else:
        start = plan['warmup'] - 1
        commands.advance(start)
        before = snapshot()
        commit = commands.advance(start + plan['ticks'])
        elapsed = commands.duration()
        after = snapshot()
        _require(before != after and {before['fetch'], after['fetch']} != {'00000000'},
                 '计时窗内没有观察到 CPU 活动')
        _emit(phase='timing', ticks=plan['ticks'], elapsed_ns=elapsed, commit=commit,
              before=before, after=after, ram=memory())


def _trial(root, dest, arm, task, env):
    dest.mkdir()
    command = [sys.executable, '-X', 'utf8', '-B', str(Path(__file__).resolve()),
               '_child', str(root / 'plan.json'), arm, task]
    _write(dest / 'command.json', command)
    stdout = dest / 'stdout.jsonl'
    with stdout.open('wb') as out, (dest / 'stderr.log').open('wb') as err:
        result = subprocess.run(command, env=env, cwd=dest, stdout=out, stderr=err, timeout=90)
    _require(result.returncode == 0, f'宿主退出 {result.returncode}：{dest}')
    rows = [json.loads(line) for line in stdout.read_bytes().splitlines() if line.startswith(b'{')]
    _require(rows and rows[0]['phase'] == 'affinity' and
             rows[-1] == {'phase': 'close', 'status': 'exited_clean'}, f'不完整的回执：{dest}')
    return rows[1:]


def _run(args):
    case = _json(args.case)
    base = args.case.parent
    work = args.output.resolve()
    _require(case['ram'] and args.pairs >= 1 and args.warmup >= 1 and args.ticks >= 1 and
             (args.cpu is None or 0 <= args.cpu < 64) and
             type(case['registers_id']) is int and case['registers_id'] > 0 and
             type(case['fetch_offset']) is int and case['fetch_offset'] >= 0,
             '要求 RAM、有效寄存器/取指绑定、正热身和计时拍数；CPU 序号为 0–63')
    game = args.game.resolve()
    _require((game / 'Turing Complete.exe').is_file(), f'无法识别游戏目录：{game}')
    factory = _file(game / 'compile_real.dll')
    _require(factory['sha256'] == _REFERENCE_SHA, '原厂 compile_real.dll 与归档运行时构建不符')
    plan = {'source': _file(base / case['source']), 'compile_real': factory,
            'ram': {key: _file(base / path) for key, path in case['ram'].items()},
            'registers_id': case['registers_id'], 'fetch_offset': case['fetch_offset'],
            'products': {'ref': _product(base / case['reference']),
                         'A': _product(args.a), 'B': _product(args.b)},
            'warmup': args.warmup, 'ticks': args.ticks, 'cpu': args.cpu, 'pairs': args.pairs}
    env = os.environ | {'TC_GAME_DIR': str(game)}
    work.mkdir(parents=True)
    _write(work / 'plan.json', plan)
    report = {'status': 'failed', 'pairs': []}
    try:
        expected = _trial(work, work / 'semantic-ref', 'ref', 'semantic', env)
        for arm in ('A', 'B'):
            actual = _trial(work, work / f'semantic-{arm}', arm, 'semantic', env)
            _require(actual == expected, f'{arm} 的检查点与原厂产物有差异')
        report['semantic_rows'] = len(expected)
        fingerprint = None
        for i in range(args.pairs):
            order = 'AB' if i % 2 == 0 else 'BA'
            rates = {}
            for arm in order:
                rows = _trial(work, work / f'timing-{i + 1:02d}-{arm}', arm, 'timing', env)
                timed, = (row for row in rows if row['phase'] == 'timing')
                elapsed = timed.pop('elapsed_ns')
                if fingerprint is None:
                    fingerprint = rows
                _require(fingerprint == rows, f'第 {i + 1} 对 {arm} 的定拍负载不匹配')
                rates[arm] = timed['ticks'] * 1000 / elapsed  # Mtick/s
            report['pairs'].append({'order': order, 'mtick_s': rates,
                                    'change_pct': (rates['B'] / rates['A'] - 1) * 100})
        report.update(status='ok', median_change_pct=statistics.median(
            row['change_pct'] for row in report['pairs']))
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as problem:
        report['reason'] = str(problem)
        raise
    finally:
        _write(work / 'result.json', report)
    print(work / 'result.json')


def main():
    if sys.argv[1:2] == ['_child']:
        _, _, plan_path, arm, task = sys.argv
        plan = _json(Path(plan_path))
        _unchanged(plan['compile_real'])
        _emit(phase='affinity', mask=_affinity(plan['cpu']))
        _replay(plan, arm, task)
        return
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('case', 'game', 'a', 'b', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--warmup', type=int, default=1_000_000)
    parser.add_argument('--ticks', type=int, default=50_000_000)
    parser.add_argument('--pairs', type=int, default=4)
    parser.add_argument('--cpu', type=int)
    try:
        _run(parser.parse_args())
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as problem:
        parser.exit(1, f'{problem}\n')


if __name__ == '__main__':
    main()
