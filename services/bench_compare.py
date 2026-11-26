"""从两轮原始采样复算读数，不依赖游戏。"""

import json
import math
from pathlib import Path
import statistics

from services.bench_sim import BenchError


VERSION = 1
OK_STATUS = 'ok'
MIN_KEPT_SAMPLES = 3
_DIGEST_LENGTH = 64
_HEX = frozenset('0123456789abcdef')
_REQUIRED = (
    'version', 'status', 'game_sha256', 'workload_sha256', 'warmup', 'samples',
    'cycle_before', 'cycle_after', 'elapsed_seconds',
)


def _real(value: object, detail: str) -> float:
    if type(value) not in (int, float) or not math.isfinite(value):
        raise BenchError(f'{detail} 必须是有限数值：{value!r}')
    return float(value)


def _count(value: object, detail: str) -> int:
    if type(value) is not int or value <= 0:
        raise BenchError(f'{detail} 必须是正整数拍计数：{value!r}')
    return value


def _digest(value: object, detail: str) -> str:
    text = value.lower() if isinstance(value, str) else ''
    if len(text) != _DIGEST_LENGTH or not _HEX.issuperset(text):
        raise BenchError(f'{detail} 必须是 64 位十六进制：{value!r}')
    return text


def _load(path: Path) -> dict:
    try:
        run = json.loads(path.read_text(encoding='utf-8'))
    except (OSError, ValueError) as problem:
        raise BenchError(f'无法读取采样记录 {path}：{problem}') from problem
    if not isinstance(run, dict):
        raise BenchError(f'采样记录必须是 JSON 对象：{path}')
    missing = [field for field in _REQUIRED if field not in run]
    if missing:
        raise BenchError(f'{path} 缺字段：{", ".join(missing)}')
    if type(run['version']) is not int or run['version'] != VERSION:
        raise BenchError(f'{path} 只接受版本 {VERSION}：{run["version"]!r}')
    if run['status'] != OK_STATUS:
        raise BenchError(f'{path} 这一轮没有完成，不给吞吐结论：status={run["status"]!r}')
    return run


def _points(path: Path, run: dict) -> list[tuple[float, float]]:
    """含 warmup 的原始 (t, hz)：时间严格增加，主频有限且为正。"""
    samples = run['samples']
    if not isinstance(samples, list):
        raise BenchError(f'{path} 的 samples 必须是数组')
    points = []
    for index, sample in enumerate(samples):
        detail = f'{path} 的第 {index} 个采样'
        if not isinstance(sample, dict) or 't' not in sample or 'hz' not in sample:
            raise BenchError(f'{detail} 必须含 t、hz')
        t = _real(sample['t'], f'{detail} t')
        hz = _real(sample['hz'], f'{detail} hz')
        if hz <= 0:
            raise BenchError(f'{detail} 的主频必须为正：{hz!r}')
        if points and t <= points[-1][0]:
            raise BenchError(f'{detail} 的时间必须严格增加：{t} 不大于 {points[-1][0]}')
        points.append((t, hz))
    return points


def _warmup(path: Path, run: dict, points: list[tuple[float, float]]) -> int:
    warmup = run['warmup']
    if type(warmup) is not int or not 0 <= warmup <= len(points) - MIN_KEPT_SAMPLES:
        raise BenchError(
            f'{path} 的 warmup 无效或去热身后不足 {MIN_KEPT_SAMPLES} 个采样：'
            f'{warmup!r} / {len(points)}')
    return warmup


def _summary(path: Path, run: dict, points: list[tuple[float, float]], warmup: int) -> dict:
    kept = points[warmup:]
    window = kept[-1][0] - kept[0][0]
    if window <= 0:
        raise BenchError(f'{path} 的采样窗长度必须为正：{window}')
    cycles = (_count(run['cycle_after'], f'{path} 的 cycle_after') -
              _count(run['cycle_before'], f'{path} 的 cycle_before'))
    if cycles <= 0:
        raise BenchError(f'{path} 的拍计数没有前进：{run["cycle_before"]!r} → {run["cycle_after"]!r}')
    elapsed = _real(run['elapsed_seconds'], f'{path} 的 elapsed_seconds')
    if elapsed <= 0:
        raise BenchError(f'{path} 的 elapsed_seconds 必须为正：{elapsed!r}')
    values = [hz for _, hz in kept]
    median = statistics.median(values)
    return {
        'median_hz': median,
        'cycle_hz': cycles / window,
        'spread_pct': (max(values) - min(values)) / median * 100,
    }


def compare_runs(before: Path, after: Path) -> dict:
    """按各自原始点复算两轮；compiler 与产物摘要不参与比对。

    `delta_pct` 用中位数口径（与 `tools/freq` 的 `relative_pct` 一致）；`cycle_hz`
    是同一采样窗内的拍数÷时间，供交叉读数。
    """
    before, after = Path(before), Path(after)
    first = _load(before)
    second = _load(after)
    for field, name in (('game_sha256', '游戏'), ('workload_sha256', '工作负载')):
        left = _digest(first[field], f'{before} 的 {field}')
        right = _digest(second[field], f'{after} 的 {field}')
        if left != right:
            raise BenchError(f'两轮不是同一{name}：{left} 与 {right}')
    first_points = _points(before, first)
    second_points = _points(after, second)
    first_warmup = _warmup(before, first, first_points)
    second_warmup = _warmup(after, second, second_points)
    if first_warmup != second_warmup or len(first_points) != len(second_points):
        raise BenchError(
            f'两轮的 warmup 或采样数不同，不是同一采样窗：'
            f'{first_warmup}/{len(first_points)} 与 {second_warmup}/{len(second_points)}')
    result = {
        'before': _summary(before, first, first_points, first_warmup),
        'after': _summary(after, second, second_points, second_warmup),
    }
    result['delta_pct'] = (result['after']['median_hz'] / result['before']['median_hz'] - 1) * 100
    return result
