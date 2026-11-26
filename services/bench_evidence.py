"""Correlate source, compiler output and JIT receipt from a private game PID."""

from collections.abc import Callable
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re

from services.bench_sim import BenchError


_POINTER = re.compile(rb'(\bPtr |raw_cast\(<(?:Arr|Ptr)\[[^>\r\n]*\]>, )([0-9]+)\b')
_WIRE = re.compile(rb'(set_setting\(sim_short_circuit_any_top_level_wire_id, U64 )([0-9]+)\b')
_SCORE = re.compile(rb'^(def get_(?:gate|delay)_score\(\) Int \{ return )-?[0-9]+', re.M)


@dataclass(frozen=True)
class LiveCapture:
    pid: int
    compile_seq: int
    jit_seq: int
    entry: int
    source: bytes
    artifact_sha256: str


def _ordinal(pattern: re.Pattern[bytes], source: bytes) -> bytes:
    labels: dict[int, bytes] = {}

    def substitute(match: re.Match[bytes]) -> bytes:
        value = int(match[2])
        if value == 0:
            return match[1] + b'0'
        label = labels.setdefault(value, f'@{len(labels)}'.encode('ascii'))
        return match[1] + label

    return pattern.sub(substitute, source)


def canonical_source(source: bytes) -> bytes:
    """Keep data and pointer aliases; ignore process addresses, UI IDs and scores."""
    source = source.replace(b'\r\n', b'\n')
    source = _ordinal(_POINTER, source)
    source = _ordinal(_WIRE, source)
    return _SCORE.sub(rb'\g<1>@', source)


def _read_marker(path: Path, kind: str, pid: int) -> tuple[int, int]:
    record = json.loads(path.read_text(encoding='utf-8'))
    if not isinstance(record, dict):
        raise BenchError(f'无效的取证记录：{path}')
    seq, entry, owner = (record.get(key) for key in ('seq', 'entry', 'pid'))
    if (type(seq) is not int or type(entry) is not int or type(owner) is not int
            or seq <= 0 or not 0 <= entry < (1 << 31) or owner != pid
            or path.name != f'{kind}-{seq:06d}.json'):
        raise BenchError(f'取证记录的 PID、序号或入口无效：{path}')
    return seq, entry


def _match_live_capture(root: Path, pid: int, expected_source: bytes) -> LiveCapture:
    jits = [(_read_marker(p, 'jit', pid), p) for p in root.glob('jit-*.json')]
    if not jits:
        raise BenchError(f'没有当前进程的 JIT 取证：{root}')
    (jit_seq, entry), marker = max(jits)
    artifact = marker.with_suffix('.bin').read_bytes()
    if not 0 <= entry < len(artifact):
        raise BenchError(f'JIT 入口不在机器码里：{marker}')
    matches = []
    newest_compile = 0
    for path in root.glob('compile-*.json'):
        seq, compile_entry = _read_marker(path, 'compile', pid)
        newest_compile = max(newest_compile, seq)
        if compile_entry == entry and path.with_suffix('.bin').read_bytes() == artifact:
            matches.append((seq, path))
    if len(matches) != 1:
        raise BenchError(
            f'实际 JIT 产物没有唯一的编译记录（匹配 {len(matches)} 条）：{marker}',
        )
    compile_seq, compiled = matches[0]
    if compile_seq != newest_compile:
        raise BenchError(f'有更新的编译记录，当前 JIT 尚未采用：{root}')
    source = compiled.with_suffix('.si').read_bytes()
    if (not source or not expected_source
            or canonical_source(source) != canonical_source(expected_source)):
        raise BenchError(f'实际加载的电路与预期 Simplex 不同：{compiled.with_suffix(".si")}')
    return LiveCapture(pid, compile_seq, jit_seq, entry, source,
                       hashlib.sha256(artifact).hexdigest())


def match_live_capture(root: Path, pid: int, expected_source: bytes) -> LiveCapture:
    """Require the latest JIT publication, matched by bytes and entry, not time."""
    try:
        return _match_live_capture(root, pid, expected_source)
    except (OSError, ValueError) as problem:
        raise BenchError(f'无法读取私有会话证据 {root}：{problem}') from problem


def validate_ram(
    source: bytes, memory_id: int, image: bytes,
    read: Callable[[int, int], bytes | None],
) -> int:
    """Check reset and active RAM of the proven circuit before starting it."""
    if not (type(memory_id) is int and 0 < memory_id < 1 << 63):
        raise BenchError(f'内存 ID 无效：{memory_id!r}')
    if not any(image):
        raise BenchError('程序镜像为空或全零，不能作为运行程序的证据')
    for name in (f'RESET_DATA_{memory_id}', f'DATA_{memory_id}'):
        pattern = rb'^const #' + name.encode('ascii') + rb'[ \t]+= Ptr ([0-9]+)\b'
        matches = re.findall(pattern, source, re.M)
        if len(matches) != 1 or not 0 < int(matches[0]) < 1 << 63:
            raise BenchError(f'当前电路中没有唯一的 RAM 指针：{name}')
        address = int(matches[0])
        observed = read(address, len(image))
        if observed != image:
            actual = '不可读' if observed is None else hashlib.sha256(observed).hexdigest()
            raise BenchError(f'{name} 与程序镜像不符：实际 {actual}')
    return len(image)
