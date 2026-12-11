"""Recompute the SDK benchmark from the original per-process receipts."""

from configparser import ConfigParser
from hashlib import sha256
import statistics

from services import sdk_bench_evidence as evidence
from services.sdk_session import BOARD, digest, snapshot, verify


def arm_order(blocks):
    return [arm for index in range(blocks)
            for arm in ('ABBA' if index % 2 == 0 else 'BAAB')]


def trial_name(index, arm):
    return f'{index:02d}-{arm}'


def _trial(root, name, suite, arm, expected, program_image):
    directory = root / name
    inputs = evidence.load(directory / 'inputs.json')
    result = evidence.load(directory / 'result.json')
    verify(result['status'] == 'ok' and inputs['arm'] == suite['arms'][arm] and
           inputs['profile'] == suite['profile'] and
           digest(directory / 'staged-circuit.data') == inputs['staged_board'],
           f'{name}: 暂存板、工作负载或编译器身份不符')
    modes = (('reference.ini', 'ref'), ('board.ini', inputs['arm']['mode']))
    for filename, mode in modes:
        parser = ConfigParser(interpolation=None)
        # Values other than the runtime path are ASCII; archives can move across code pages.
        parser.read_string((directory / filename).read_bytes().decode('latin-1'))
        options = dict(parser['opt'])
        options.pop('toolkit_root')
        verify(options == ({'compiler': mode, 'stdlib': 'on', 'rewrite': 'off',
                            'circuit_opt': 'on'} | inputs['arm']['options']),
               f'{name}: {filename} 与预登记配置不符')
    startup = evidence.load(directory / 'startup.json')
    pid = result['pid']
    verify(startup['pid'] == pid and startup['rows'] and
           all(row['impl'] == 'ref' for row in startup['rows']), f'{name}: 原厂启动证据不符')
    manifest = directory / 'runtime/tmp/hook/manifest.tsv'
    jits = snapshot(directory / 'capture')[1]
    verify(jits, f'{name}: 未找到 JIT 收据')
    adopted = evidence.match_adoption(manifest, startup['rows'], jits[-1], pid,
                                      expected, inputs['arm']['mode'])
    verify(adopted is not None, f'{name}: 未配对编译/JIT')
    source, proof = adopted
    verify(proof == evidence.load(directory / 'adoption.json') and
           source == (directory / 'board.si').read_bytes(), f'{name}: 实际计时的 SI/JIT 不符')
    actions = evidence.load(directory / 'actions.json')
    evidence.validate_controls(actions)
    initial = evidence.load(directory / 'initial.json')
    reset = evidence.load(directory / 'post-reset.json')
    for state in (initial, reset):
        verify(state['cycle'] == -1 and state['running'] == 0, f'{name}: 冷启动或复位状态不符')
        for memory_id in suite['ram_ids']:
            image_path = (BOARD.parent / 'sandbox' / f'{memory_id}.bin').as_posix()
            verify(state['ram'][str(memory_id)]['sha256'] == suite['profile'][image_path],
                   f'{name}: 冷启动或复位 RAM 身份不符：{memory_id}')
    verify(initial['ram'] == reset['ram'], f'{name}: 冷启动与复位 RAM 不同')
    if initial['ram']:
        active = evidence.load(directory / 'active-ram.json')
        verify(active.keys() == initial['ram'].keys(), f'{name}: 停机后的活动 RAM 收据缺失')
    if program_image is not None:
        evidence.program_matches(evidence.load(directory / 'program.json'), program_image)
        verify(reset['activity']['pc_byte_address'] == initial['activity']['pc_byte_address'],
               f'{name}: PC 未复位')
    samples = evidence.load(directory / 'samples.json')
    measured = evidence.sample_summary(samples, suite['warmup'], suite['seconds'],
                                       suite['clock_millihz'])
    verify(all(result[key] == value for key, value in measured.items()),
           f'{name}: 持久化的速度或端点与原始样本不符')
    return measured['cycle_hz'], pid, initial, inputs['staged_board']


def summarize(root):
    suite = evidence.load(root / 'suite.json')
    sequence = suite['sequence']
    verify(suite['expected_sha256'] is not None, 'capture 只取证，不可作为计时批次复算')
    verify(suite['version'] == 1 and (sequence == ['A'] or
           (sequence and sequence == arm_order(len(sequence) // 4))), '不支持的批次或 A/B 顺序')
    expected = (root / 'expected.si').read_bytes()
    verify(sha256(expected).hexdigest() == suite['expected_sha256'], '预期 SI 摘要不符')
    program_image = None
    if suite['program']:
        program_image = (root / 'program.bin').read_bytes()
        memory_id = suite['program']['ram_id']
        image_path = (BOARD.parent / 'sandbox' / f'{memory_id}.bin').as_posix()
        verify(sha256(program_image).hexdigest() == suite['profile'][image_path], '预期 ROM 摘要不符')
    runs = [_trial(root, trial_name(i, arm), suite, arm, expected, program_image)
            for i, arm in enumerate(sequence, 1)]
    rates, pids, initial, boards = zip(*runs, strict=True)
    verify(len(set(pids)) == len(pids), '不同臂复用了同一 PID')
    verify(len(set(boards)) == 1, '各轮实际打开的存档字节不一致')
    state_hashes = {cold['activity']['state_sha256'] for cold in initial}
    if suite['allow_initial_state_variation'] and program_image is not None:
        for cold in initial:
            del cold['activity']['state_sha256']
    verify(all(cold == initial[0] for cold in initial), '各轮工作负载初态不相同')
    pairs = []
    if len(sequence) > 1:
        for index in range(0, len(rates), 2):
            first, second = rates[index:index + 2]
            a, b = (first, second) if sequence[index] == 'A' else (second, first)
            pairs.append((b / a - 1) * 100)
    medians = {arm: statistics.median(rate for rate, label in zip(rates, sequence, strict=True)
                                     if label == arm) for arm in sorted(set(sequence))}
    return {'status': 'ok', 'sequence': sequence, 'pids': pids,
            'initial_state_distinct_hashes': len(state_hashes),
            'rates_hz': rates, 'median_hz': medians,
            'paired_change_pct': pairs,
            'median_pair_change_pct': statistics.median(pairs) if pairs else None}
