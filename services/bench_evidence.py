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


@dataclass(frozen=True)
class SessionStage:
    """探针在入板前的最后一份阶段信号，翻成人可读的阶段名。"""

    phase: str
    summary: str
    signals: dict


class CaptureMismatch(BenchError):
    """已有完整配对证据，但它不是预期电路 —— 继续等不会变对。"""

    def __init__(self, message: str, capture: LiveCapture, source_path: Path) -> None:
        super().__init__(message)
        self.capture = capture
        self.source_path = source_path

    def describe(self) -> dict:
        return {
            'pid': self.capture.pid, 'compile_seq': self.capture.compile_seq,
            'jit_seq': self.capture.jit_seq, 'entry': self.capture.entry,
            'source_sha256': hashlib.sha256(self.capture.source).hexdigest(),
            'artifact_sha256': self.capture.artifact_sha256,
            'source_path': str(self.source_path),
        }


_STAGE_FIELDS = (
    'button_calls', 'sandbox_calls', 'first_menu_ms', 'sandbox_last_ms',
    'attempted_ms', 'enter_failures', 'entered', 'compile_seq', 'jit_seq',
)
_ENTER_DELAY_MS = 4000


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


def session_stage(root: Path, pid: int) -> SessionStage:
    """说明私有会话停在了哪一步 —— 没有信号不等于电路不对。"""
    path = root / 'stage.json'
    if not path.is_file():
        return SessionStage('no_signal', '探针没有留下任何阶段信号', {})
    try:
        record = json.loads(path.read_text(encoding='utf-8'))
    except (OSError, ValueError) as problem:
        raise BenchError(f'无法读取阶段信号 {path}：{problem}') from problem
    if not isinstance(record, dict):
        raise BenchError(f'无效的阶段信号：{path}')
    owner = record.get('pid')
    if type(owner) is not int or owner != pid:
        raise BenchError(f'阶段信号不是本次私有 PID {pid} 的：{path}')
    signals = {name: record.get(name) for name in _STAGE_FIELDS}
    if any(type(value) is not int or value < 0 for value in signals.values()):
        raise BenchError(f'阶段信号的字段类型或取值无效：{path}')
    entered_file = (root / 'entered.txt').is_file()
    if signals['jit_seq']:
        stage = SessionStage('jit_published', '已有 JIT 收据但未验明配对', signals)
    elif signals['compile_seq']:
        stage = SessionStage('compiled_no_jit', '已进板并编译，但还没有 JIT 收据', signals)
    elif signals['entered'] and entered_file:
        stage = SessionStage('entered_no_compile', '已进板，尚未等到本次编译', signals)
    elif signals['enter_failures']:
        stage = SessionStage('enter_failed', '已点到 Sandbox，但点击没有生效', signals)
    elif signals['attempted_ms']:
        stage = SessionStage('menu_hit', '已点击 Sandbox 但游戏停在菜单', signals)
    elif signals['sandbox_calls']:
        if signals['sandbox_last_ms'] - signals['first_menu_ms'] < _ENTER_DELAY_MS:
            stage = SessionStage('menu_pending', 'Sandbox 菜单刚出现，点击延迟未到时', signals)
        else:
            stage = SessionStage('menu_idle', 'Sandbox 菜单已在帧内，但没有一次点击被发起', signals)
    elif signals['button_calls']:
        stage = SessionStage('no_menu', '渲染帧到了，但 Sandbox 菜单从未出现', signals)
    else:
        stage = SessionStage('no_frame', '没有观察到任何渲染帧，按钮 hook 没有生效', signals)
    return stage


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
    source = compiled.with_suffix('.si').read_bytes()
    capture = LiveCapture(pid, compile_seq, jit_seq, entry, source,
                          hashlib.sha256(artifact).hexdigest())
    # 身份先于时效：配对源码已确定不是预期电路时，后续另编的记录不能把「错板」
    # 改写成「有更新的编译记录」，那样本轮的实质结论就丢了。
    if (not source or not expected_source
            or canonical_source(source) != canonical_source(expected_source)):
        raise CaptureMismatch(
            f'实际加载的电路与预期 Simplex 不同：{compiled.with_suffix(".si")}', capture,
            compiled.with_suffix('.si'),
        )
    if compile_seq != newest_compile:
        raise BenchError(f'有更新的编译记录，当前 JIT 尚未采用：{root}')
    return capture


def match_live_capture(root: Path, pid: int, expected_source: bytes) -> LiveCapture:
    """Require the latest JIT publication, matched by bytes and entry, not time."""
    try:
        return _match_live_capture(root, pid, expected_source)
    except (OSError, ValueError) as problem:
        raise BenchError(f'无法读取私有会话证据 {root}：{problem}') from problem


def source_pointer(source: bytes, name: str) -> int:
    pattern = rb'^[ \t]*(?:const|var) ' + re.escape(name.encode('ascii'))
    pattern += rb'[ \t]+= Ptr ([0-9]+)\b'
    matches = re.findall(pattern, source, re.M)
    if len(matches) != 1 or not 0 < int(matches[0]) < 1 << 63:
        raise BenchError(f'当前电路中没有唯一的指针：{name}')
    return int(matches[0])


def setting_addresses(source: bytes) -> tuple[int, int]:
    matches = re.findall(rb'^type StateIndex Enum\[([^\]\r\n]*)\]\r?$', source, re.M)
    if len(matches) != 1:
        raise BenchError('当前电路中没有唯一的 StateIndex')
    names = [name.strip() for name in matches[0].split(b',')]
    select = b'sim_cycle', b'sim_running'
    if any(names.count(name) != 1 for name in select):
        raise BenchError('当前电路缺失或重复定义拍计数或运行状态')
    base = source_pointer(source, 'settings')
    return base + names.index(select[0]) * 8, base + names.index(select[1]) * 8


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
        address = source_pointer(source, f'#{name}')
        observed = read(address, len(image))
        if observed != image:
            actual = '不可读' if observed is None else hashlib.sha256(observed).hexdigest()
            raise BenchError(f'{name} 与程序镜像不符：实际 {actual}')
    return len(image)
