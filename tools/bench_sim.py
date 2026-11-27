#!python3
"""Plan, run, or compare isolated Turing Complete benchmarks."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from libs.paths import REPO_ROOT, tmp_dir
from services.bench_compare import compare_runs
from services.bench_evidence import (
    CaptureMismatch, match_live_capture, session_stage, setting_addresses, source_pointer,
    validate_ram,
)
from services.bench_sim import BenchError, Plan, make_plan, prepare, run_directory


_BUILT_EXE = '8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21'
_REFERENCE_DLL = '95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec'
_WARMUP = 8
# 入板后到首份配对证据出现的实测跨度在秒级；宽限只是为了让「先空板、后目标板」不被误拒。
_GRACE_AFTER_MISMATCH = 8.0


def _wait_capture(evidence: Path, pid: int, expected_source: bytes, *,
                  clock=time.monotonic, pause=time.sleep,
                  grace: float = _GRACE_AFTER_MISMATCH) -> 'LiveCapture':
    """等到能配对的证据，并把「错板」与「没进板」分开报。

    不匹配时不能等到 60 s 超时：那样错板会被报成「还没有进入 Sandbox」，
    真正的原因（.si 身份不符）连同它自己的配对证据一起丢掉。但也不能一见不匹配就退：
    入板后先编一份空板再编目标板的会话会因此被误拒。所以保留**第一份**不匹配证据、
    给它一个短宽限，宽限内出现匹配就用匹配的。
    """
    deadline = clock() + 60
    problem = '还没有进入 Sandbox'
    mismatch: CaptureMismatch | None = None
    mismatch_deadline = 0.0
    while clock() < deadline:
        if (evidence / 'failed.txt').exists():
            raise BenchError(f'原生取证失败：{evidence / "failed.txt"}')
        if (evidence / 'entered.txt').is_file():
            try:
                return match_live_capture(evidence, pid, expected_source)
            except CaptureMismatch as signal:
                if mismatch is None:
                    mismatch = signal
                    mismatch_deadline = clock() + grace
                elif clock() >= mismatch_deadline:
                    raise mismatch from None
            except BenchError as signal:
                problem = str(signal)
        pause(0.1)
    if mismatch is not None:
        raise mismatch
    raise BenchError(f'未能验明私有电路：{problem}')


def _write_diagnosis(plan: Plan, evidence: Path, pid: int | None,
                     mismatch: CaptureMismatch | None = None) -> None:
    """把「等到超时」拆成具体阶段；没有配对证据时不冒充身份结论。

    这里永远不会抛：它在拒绝路径上被调用，一次写盘失败或一份读不出的收据
    不该把已经成立的「.si 身份不符」主角换成环境错误。
    """
    if mismatch is not None:
        record = {'version': 1, 'pid': mismatch.capture.pid, 'phase': 'identity_mismatch',
                  'summary': '已拿到同一私有 PID 的配对源码与产物，但其 .si 身份不是预期电路',
                  'paired': mismatch.describe()}
        stage_pid = mismatch.capture.pid
    elif pid is None:
        record = {'version': 1, 'pid': None, 'phase': 'no_process',
                  'summary': '私有进程没有起来，探针无法留下阶段信号'}
        stage_pid = None
    else:
        record = {'version': 1, 'pid': pid, 'phase': 'unknown', 'summary': ''}
        stage_pid = pid
    if stage_pid is not None:
        try:
            stage = session_stage(evidence, stage_pid)
        except (BenchError, OSError) as problem:
            # 信号读不出时保留主结论，只把失败原因附在旁边。
            record['signals_error'] = str(problem)
            if record['phase'] == 'unknown':
                record['phase'] = 'signals_unreadable'
                record['summary'] = f'阶段信号读不出：{problem}'
        else:
            record['signals'] = stage.signals
            if record['phase'] == 'unknown':
                record['phase'] = stage.phase
                record['summary'] = stage.summary
    try:
        path = plan.run_dir / 'diagnosis.json'
        path.write_text(json.dumps(record, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
    except OSError:
        # result.json 里的拒绝原因已经是判据本身；诊断只是附带证据。
        pass


def _program_observer(plan: Plan, source: bytes, read):
    program = plan.program
    if program is None:
        return None
    image_path = plan.run_dir / program.image.target
    program.image.verify(image_path)
    image = image_path.read_bytes()
    validate_ram(source, program.memory_id, image, read)
    start = source_pointer(source, '#SIMULATION_STATE')

    def read_u32(address):
        data = read(address, 4)
        if data is None or len(data) != 4:
            raise BenchError(f'无法读取程序执行证据：0x{address:x}')
        return int.from_bytes(data, 'little')

    pc_address = start + program.pc_offset
    instruction_address = start + program.instruction_offset
    reset_pc = read_u32(pc_address)
    image_words = {image[i:i + 4] for i in range(0, len(image) - 3, 4)}

    def observe():
        pcs, words = set(), set()
        for _ in range(25):
            pc = read_u32(pc_address)
            word = read_u32(instruction_address)
            if pc != reset_pc and (pc & program.pc_mask) < len(image):
                pcs.add(pc)
            if word and word.to_bytes(4, 'little') in image_words:
                words.add(word)
            time.sleep(0.003)
        if len(pcs) < 2 or len(words) < 2:
            raise BenchError('未观察到程序镜像内至少两个不同 PC 和两个非零取指字')
        return {'sha256': program.image.sha256, 'pcs': sorted(pcs), 'fetched_words': sorted(words)}

    return observe


def _measure(plan: Plan, evidence: Path, expected: bytes, pid: int, base: int,
             handle: int, samples: int) -> dict:
    from libs import winmem
    from services import simctl
    from tools.freq import probe, sampler

    capture = _wait_capture(evidence, pid, expected)
    cycle_address, running_address = setting_addresses(capture.source)

    def read(address, size):
        return winmem.rpm(handle, address, size)

    def state(address):
        data = read(address, 8)
        if data is None or len(data) != 8:
            raise BenchError(f'无法读取本次电路状态：0x{address:x}')
        return int.from_bytes(data, 'little', signed=True)

    observe = _program_observer(plan, capture.source, read)
    if probe.read_hz(handle, base) != 0 or state(running_address) != 0:
        raise BenchError('仿真不是可确认的停止状态，未发 F6')
    command = simctl.run(expected_pid=pid)
    if not command.ok:
        raise BenchError(str(command))
    start_limit = time.monotonic() + 12
    while (probe.read_hz(handle, base) or 0) <= 0 or state(running_address) != 1:
        if time.monotonic() >= start_limit:
            raise BenchError('F6 后没有进入运行状态')
        time.sleep(0.05)
    # Keep the warm-up records while timing only the following cycle interval.
    warmup = sampler.collect(handle, base, _WARMUP, drop=0)
    program_result = observe() if observe else None
    cycle_before = state(cycle_address)
    began = time.monotonic()
    kept = sampler.collect(handle, base, samples, drop=0)
    cycle_after = state(cycle_address)
    elapsed = time.monotonic() - began
    raw_samples = warmup + kept
    if (len(warmup) != _WARMUP or len(kept) != samples or
            any(not sample.hz > 0 for sample in raw_samples) or
            not 0 < cycle_before < cycle_after or state(running_address) != 1):
        raise BenchError('采样缺失、仿真中断或拍计数不前进')
    if (evidence / 'failed.txt').exists() or match_live_capture(evidence, pid, expected) != capture:
        raise BenchError('跑分期间实际机器码发生变化或探针取证失败')
    workload = {
        'board': plan.board.sha256,
        'assets': [(item.target.as_posix(), item.sha256) for item in plan.assets],
    }
    workload_hash = hashlib.sha256(json.dumps(workload, sort_keys=True).encode()).hexdigest()
    return {
        'version': 1, 'status': 'ok', 'pid': pid, 'game_sha256': plan.exe.sha256,
        'workload_sha256': workload_hash, 'compiler_sha256': plan.compiler.sha256,
        'source_sha256': hashlib.sha256(capture.source).hexdigest(),
        'artifact_sha256': capture.artifact_sha256, 'entry': capture.entry,
        'compile_seq': capture.compile_seq, 'jit_seq': capture.jit_seq,
        'warmup': _WARMUP, 'samples': [{'t': sample.t, 'hz': sample.hz} for sample in raw_samples],
        'cycle_before': cycle_before, 'cycle_after': cycle_after, 'elapsed_seconds': elapsed,
        'program': program_result,
    }


def _write_result(plan: Plan, result: dict) -> None:
    path = plan.run_dir / 'result.json'
    path.write_text(json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False) + '\n',
                    encoding='utf-8')


def _run(plan: Plan, samples: int) -> dict:
    from services.bench_process import launch, refuse_running_game

    refuse_running_game()
    if plan.exe.sha256 != _BUILT_EXE or plan.compiler.sha256 != _REFERENCE_DLL:
        raise BenchError('当前实机探针只支持已验证的 build 25294874 和其原厂编译器')
    if plan.expected_source is None or not 3 <= samples <= 120:
        raise BenchError('run 需要已固定的 expected_source；采样数须在 3..120')
    ram_images = any(item.target.parent == plan.board.target.parent / 'sandbox'
                     and item.target.suffix.lower() == '.bin' for item in plan.assets)
    if ram_images and plan.program is None:
        raise BenchError('用例含 Sandbox 镜像，必须指定 program 才能出分')
    native = REPO_ROOT / 'native/build'
    loader, probe = native / 'tc_loader.exe', native / 'tc_bench_probe.dll'
    if not loader.is_file() or not probe.is_file():
        raise BenchError('先运行 cmake --build native/build --target tc_loader tc_bench_probe')
    prepare(plan)
    evidence = plan.run_dir / 'evidence'
    pid = None
    try:
        private = plan.run_dir / plan.compiler.target
        private.rename(private.with_name('compile_real.dll'))
        shutil.copyfile(probe, private)
        evidence.mkdir()
        expected = (plan.run_dir / plan.expected_source.target).read_bytes()
        with launch(plan, loader, private, evidence) as (handle_pid, base, handle):
            pid = handle_pid
            result = _measure(plan, evidence, expected, pid, base, handle, samples)
    except CaptureMismatch as mismatch:
        _write_result(plan, {'version': 1, 'status': 'blocked', 'reason': str(mismatch)})
        _write_diagnosis(plan, evidence, pid, mismatch)
        raise BenchError(f'{mismatch}；诊断在 {plan.run_dir}') from mismatch
    except (BenchError, OSError, subprocess.SubprocessError) as problem:
        _write_result(plan, {'version': 1, 'status': 'blocked', 'reason': str(problem)})
        if evidence.is_dir():
            _write_diagnosis(plan, evidence, pid)
        raise BenchError(f'{problem}；诊断在 {plan.run_dir}') from problem
    _write_result(plan, result)
    return result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    plan_parser = commands.add_parser('plan', help='核对用例并显示私有启动计划，不写文件')
    run_parser = commands.add_parser('run', help='启动私有游戏并留下同请求证据')
    for command in (plan_parser, run_parser):
        command.add_argument('--case', type=Path, required=True, help='用例 JSON')
        command.add_argument('--label', required=True, help='唯一运行名')
    run_parser.add_argument('--samples', type=int, default=30, help='去掉热身后的样本数')
    compare = commands.add_parser('compare', help='从两份原始证据复算，不启动游戏')
    compare.add_argument('before', type=Path)
    compare.add_argument('after', type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == 'compare':
            result = compare_runs(args.before, args.after)
        else:
            root = tmp_dir() / 'bench-sim'
            plan = make_plan(args.case, run_directory(root, args.label))
            result = plan.describe() if args.command == 'plan' else _run(plan, args.samples)
        print(json.dumps(result, ensure_ascii=False, indent=2, allow_nan=False))
    except (BenchError, OSError) as problem:
        print(f'bench_sim: {problem}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    raise SystemExit(main())
