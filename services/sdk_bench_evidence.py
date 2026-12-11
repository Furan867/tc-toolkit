"""Live SDK benchmark checks that can also be run on archived evidence."""

import csv
from hashlib import sha256
import json
import math
from pathlib import Path
import statistics

from services.bench_evidence import canonical_source
from services.sdk_session import verify


def save(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def load(path):
    return json.loads(path.read_text(encoding='utf-8'))


def manifest_rows(manifest):
    if not manifest.is_file():
        return []
    # The game can still be appending the last row while the controller polls.
    data = manifest.read_text(encoding='utf-8')
    complete, _, _ = data.rpartition('\n')
    return list(csv.DictReader(complete.splitlines(), delimiter='\t'))


def _captured(root, row, kind):
    name = row[kind]
    verify(name and Path(name).name == name, f'非法编译清单路径：{name!r}')
    payload = (root / name).read_bytes()
    verify(len(payload) == int(row[f'{kind}_len']) and
           sha256(payload).hexdigest() == row[f'{kind}_sha256'],
           f'编译清单字节数或摘要不符：{name}')
    return payload


def match_adoption(manifest, startup, marker, pid, expected_source, impl):
    """Return None until the latest JIT and newest compiler output agree."""
    rows = manifest_rows(manifest)
    verify(rows[:len(startup)] == startup, '启动阶段的编译清单被替换')
    if len(rows) <= len(startup):
        return None
    jit = load(marker)
    verify(jit['pid'] == pid and marker.name == f'jit-{jit["seq"]:06d}.json',
           f'JIT 收据 PID 或序号不符：{marker}')
    loaded = marker.with_suffix('.bin').read_bytes()
    verify(0 <= jit['entry'] < len(loaded), f'JIT 入口不在产物内：{marker}')
    matches = []
    for row in rows[len(startup):]:
        if row['out'] and int(row['r2'], 16) == jit['entry']:
            artifact = _captured(manifest.parent, row, 'out')
            # Bit 62 says the compiler, not the game, owns the allocated buffer.
            header = int.from_bytes(artifact[:8], 'little')
            verify(header in (len(artifact), len(artifact) | (1 << 62)),
                   '编译产物的所有权头不符')
            if artifact[8:] == loaded:
                matches.append(row)
    verify(len(matches) <= 1, f'JIT 对应多条新编译记录：{marker}')
    if not matches or matches[0] != rows[-1]:
        return None
    row = matches[0]
    verify(row['impl'] == impl and (impl == 'ref' or row['stdlib'] == 'on'),
           f'实际走了 {row["impl"]}，预期 {impl}（不接受回退）')
    source = _captured(manifest.parent, row, 'src')
    canonical = canonical_source(source)
    verify(bool(canonical) and (expected_source is None or
                               canonical == canonical_source(expected_source)),
           f'实际 JIT 对应的 SI 不是预期的板：{manifest.parent / row["src"]}')
    return source, {'manifest_row': row, 'marker': marker.name, 'jit': jit,
                    'jit_sha256': sha256(loaded).hexdigest(),
                    'canonical_source_sha256': sha256(canonical).hexdigest()}


def sample_summary(samples, warmup, seconds, clock):
    verify(len(samples) == warmup + seconds + 1 and warmup >= 0 and seconds >= 2,
           '原始样本数与固定时间窗不符')
    for slot, sample in enumerate(samples):
        verify(sample['slot'] == slot and sample['running'] == 1 and
               sample['speed_millihz'] == clock and type(sample['cycle']) is int and
               sample['cycle'] >= 0 and math.isfinite(sample['t']) and
               (slot == 0 or (sample['t'] > samples[slot - 1]['t'] and
                              sample['cycle'] > samples[slot - 1]['cycle'])),
               f'第 {slot} 个样本未持续运行、拍数/时间未推进或时钟改变')
    kept = samples[warmup:]
    first, last = kept[0], kept[-1]
    elapsed = last['t'] - first['t']
    rate = (last['cycle'] - first['cycle']) / elapsed
    verify(all(type(row['hz']) in (int, float) and math.isfinite(row['hz']) and
               row['hz'] > 0 for row in kept), '计时窗内缺少有效的游戏主频读数')
    displayed = statistics.median(row['hz'] for row in kept)
    verify(len({row['activity']['state_sha256'] for row in kept}) >= 3,
           '计时窗内没有足够的电路状态变化')
    verify(0 < rate < clock / 1000 * .8 and abs(displayed / rate - 1) < .12,
           f'触到限速或游戏主频与拍数差距过大：{rate:g} / {displayed:g} Hz')
    return {'cycle_hz': rate, 'displayed_median_hz': displayed, 'elapsed_seconds': elapsed,
            'cycle_before': first['cycle'], 'cycle_after': last['cycle']}


def validate_controls(actions):
    verify([row['command'] for row in actions] == ['run', 'pause', 'paused', 'reset',
                                                   'reset-cycle'], 'SDK 控制回执缺失')
    run, pause, paused, reset, reset_cycle = (row['cycle'] for row in actions)
    verify(run == reset_cycle == -1 and run < pause <= paused == reset and
           len({row['generation'] for row in actions}) == 1, 'SDK 运行、暂停或复位不一致')


def program_matches(observations, image):
    matches = set()
    for item in observations:
        pc, instruction = item['pc_byte_address'], item['fetched_word']
        if 0 <= pc <= len(image) - 4 and instruction and (
                image[pc:pc + 4] == instruction.to_bytes(4, 'little')):
            matches.add((pc, instruction))
    verify(len({pc for pc, _ in matches}) >= 2, '未观察到至少两个地址的 PC/ROM 取指匹配')
    return sorted(matches)
