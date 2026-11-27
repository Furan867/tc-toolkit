"""Prepare isolated inputs for an unmodified Turing Complete reference run."""

from dataclasses import dataclass
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import shutil


GAME_EXE = 'Turing Complete.exe'
GAME_DIRECTORIES = ('asset', 'campaign', 'translations')
GAME_LIBRARIES = (
    'game_engine.dll', 'libgcc_s_seh-1.dll', 'libwinpthread-1.dll',
    'soft_oal.dll', 'steam_api64.dll',
)
PROFILE = Path('home/AppData/Roaming/Turing Complete')
BOARD_TARGET = Path('schematics/architecture/Default/circuit.data')
SETTINGS = (
    ('setting_window_mode', 'true'),
    ('setting_window_position', '0'),
    ('setting_window_size', '52430000'),
    ('setting_language', 'Chinese (Simplified)'),
)
_DIGEST = re.compile(r'[0-9a-fA-F]{64}')
_RESERVED = re.compile(r'CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(?:COM|LPT)[0-9¹²³]', re.I)
_CASE_KEYS = {
    'version', 'game', 'exe_sha256', 'compiler', 'compiler_sha256',
    'board', 'board_sha256', 'assets',
}
_OPTIONAL_CASE_KEYS = {'expected_source', 'program'}


class BenchError(Exception):
    """The setup cannot establish the requested private run."""


@dataclass(frozen=True)
class InputFile:
    source: Path
    sha256: str
    target: Path

    def verify(self, path: Path) -> None:
        actual = _sha256(path)
        if actual != self.sha256:
            raise BenchError(f'{path} SHA-256 不匹配：期望 {self.sha256}，实际 {actual}')

    def describe(self) -> dict[str, str]:
        return {
            'source': str(self.source), 'sha256': self.sha256,
            'target': self.target.as_posix(),
        }


@dataclass(frozen=True)
class Program:
    image: InputFile
    memory_id: int
    pc_offset: int
    instruction_offset: int
    pc_mask: int

    def describe(self) -> dict:
        return {
            'image': self.image.describe(), 'memory_id': self.memory_id,
            'pc_offset': self.pc_offset, 'instruction_offset': self.instruction_offset,
            'pc_mask': self.pc_mask,
        }


@dataclass(frozen=True)
class Plan:
    case: Path
    run_dir: Path
    game: Path
    exe: InputFile
    compiler: InputFile
    board: InputFile
    assets: tuple[InputFile, ...]
    runtime: tuple[InputFile, ...]
    expected_source: InputFile | None
    program: Program | None

    def describe(self) -> dict:
        return {
            'version': 1, 'case': str(self.case), 'run_dir': str(self.run_dir),
            'game_source': str(self.game), 'game': str(self.run_dir / self.exe.target),
            'profile': str(self.run_dir / PROFILE),
            'exe': self.exe.describe(), 'compiler': self.compiler.describe(),
            'board': self.board.describe(), 'assets': [item.describe() for item in self.assets],
            'runtime': [item.describe() for item in self.runtime], 'settings': dict(SETTINGS),
            'expected_source': self.expected_source.describe() if self.expected_source else None,
            'program': self.program.describe() if self.program else None,
        }

    @property
    def files(self) -> tuple[InputFile, ...]:
        core = self.exe, self.compiler, self.board, *self.assets, *self.runtime
        return core if self.expected_source is None else (*core, self.expected_source)


def _sha256(path: Path) -> str:
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def _unique_keys(pairs: list[tuple[str, object]]) -> dict:
    result = {}
    for key, value in pairs:
        if key in result:
            raise BenchError(f'用例 JSON 键重复：{key}')
        result[key] = value
    return result


def _valid_windows_part(part: str) -> bool:
    return (bool(part) and part[-1] not in ' .' and
            not any(c in '<>:"/\\|?*' or ord(c) < 32 for c in part) and
            not _RESERVED.fullmatch(part.split('.')[0].rstrip()))


def run_directory(root: Path, label: str) -> Path:
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]{0,63}', label) or not _valid_windows_part(label):
        raise BenchError(f'无效的 label：{label!r}')
    if root.resolve() != root.absolute():
        raise BenchError(f'运行根目录不能通过重定向路径访问：{root}')
    return root / label


def _asset_target(name: str) -> Path:
    if not all(map(_valid_windows_part, name.split('/'))):
        raise BenchError(f'assets 必须是相对 schematics/ 的 Windows 可用路径：{name!r}')
    return Path('schematics', *PurePosixPath(name).parts)


def _resolve_input(base: Path, value: object, key: str) -> Path:
    if not isinstance(value, str) or not value:
        raise BenchError(f'{key} 必须是非空路径')
    path = Path(value)
    if path.anchor and not path.is_absolute():
        raise BenchError(f'{key} 必须是相对路径或完整绝对路径：{value!r}')
    return (base / path).resolve(strict=True)


def _pinned(source: Path, digest: object, target: Path) -> InputFile:
    if not isinstance(digest, str) or not _DIGEST.fullmatch(digest):
        raise BenchError(f'{source} 的 SHA-256 必须为 64 位十六进制')
    item = InputFile(source, digest.lower(), target)
    item.verify(source)
    return item


def _fresh(run_dir: Path) -> None:
    if run_dir.exists() or run_dir.is_symlink():
        raise BenchError(f'运行目录已存在，拒绝覆盖：{run_dir}')


def _asset_input(base: Path, entry: object, key: str, target: Path) -> InputFile:
    if not isinstance(entry, dict) or set(entry) != {'file', 'sha256'}:
        raise BenchError(f'{key} 必须含且只含 file、sha256')
    source = _resolve_input(base, entry['file'], f'{key}.file')
    return _pinned(source, entry['sha256'], target)


def _program(entry: object, assets: list[InputFile]) -> Program:
    fields = ('memory_id', 'pc_offset', 'instruction_offset', 'pc_mask')
    if (not isinstance(entry, dict) or set(entry) != set(fields)
            or any(type(entry[key]) is not int for key in fields)):
        raise BenchError(f'program 必须指定整数：{", ".join(fields)}')
    memory_id, pc, instruction, mask = (entry[key] for key in fields)
    if not (0 < memory_id < 1 << 63 and 0 <= pc <= (1 << 32) - 4
            and 0 <= instruction <= (1 << 32) - 4 and pc != instruction
            and 0 < mask < 1 << 32 and (mask & (mask + 1)) == 0):
        raise BenchError('program 的永久内存 ID、观察偏移或 PC 掩码无效')
    target = PROFILE / BOARD_TARGET.parent / 'sandbox' / f'{memory_id}.bin'
    for item in assets:
        if item.target == target:
            return Program(item, memory_id, pc, instruction, mask)
    raise BenchError(f'program 没有对应的已固定镜像：{target}')


def _make_plan(case_file: Path, run_dir: Path) -> Plan:
    _fresh(run_dir)
    run_dir = run_dir.resolve()
    case_file = case_file.resolve(strict=True)
    case = json.loads(case_file.read_text(encoding='utf-8'), object_pairs_hook=_unique_keys)
    if (not isinstance(case, dict) or not _CASE_KEYS <= set(case)
            or not set(case) <= _CASE_KEYS | _OPTIONAL_CASE_KEYS
            or type(case['version']) is not int or case['version'] != 1):
        raise BenchError(f'版本 1 用例必填字段：{", ".join(sorted(_CASE_KEYS))}')
    base = case_file.parent
    game = _resolve_input(base, case['game'], 'game')
    for directory in GAME_DIRECTORIES:
        if not (game / directory).is_dir():
            raise BenchError(f'游戏资源目录缺失：{game / directory}')
    exe = _pinned((game / GAME_EXE).resolve(strict=True), case['exe_sha256'],
                  Path('game') / GAME_EXE)
    compiler = _pinned(_resolve_input(base, case['compiler'], 'compiler'),
                       case['compiler_sha256'], Path('game/compile.dll'))
    board = _pinned(_resolve_input(base, case['board'], 'board'), case['board_sha256'],
                    PROFILE / BOARD_TARGET)
    if not isinstance(case['assets'], dict):
        raise BenchError('assets 必须是相对目的路径到 {file, sha256} 的对象')
    targets = {tuple(piece.casefold() for piece in BOARD_TARGET.parts)}
    assets = []
    for name, entry in sorted(case['assets'].items()):
        target = _asset_target(name)
        parts = tuple(piece.casefold() for piece in target.parts)
        if any(parts[:len(other)] == other or other[:len(parts)] == parts for other in targets):
            raise BenchError(f'资产目的路径重名或相互包含：{name}')
        assets.append(_asset_input(base, entry, f'assets[{name!r}]', PROFILE / target))
        targets.add(parts)
    program = _program(case['program'], assets) if 'program' in case else None
    expected = (
        _asset_input(base, case['expected_source'], 'expected_source', Path('expected.si'))
        if 'expected_source' in case else None
    )
    runtime = []
    for name in GAME_LIBRARIES:
        source = (game / name).resolve(strict=True)
        runtime.append(InputFile(source, _sha256(source), Path('game') / name))
    plan = Plan(case_file, run_dir, game, exe, compiler, board, tuple(assets),
                tuple(runtime), expected, program)
    for source in (game, case_file, *(item.source for item in plan.files)):
        if source.is_relative_to(run_dir) or run_dir.is_relative_to(source):
            raise BenchError(f'运行目录与输入重叠：{run_dir} / {source}')
    return plan


def make_plan(case_file: Path, run_dir: Path) -> Plan:
    """Validate exact inputs without creating a directory or launching the game."""
    try:
        return _make_plan(case_file, run_dir)
    except (OSError, ValueError, RuntimeError) as problem:
        raise BenchError(f'无法读取用例 {case_file}：{problem}') from problem


def prepare(plan: Plan) -> None:
    """Stage a fresh private game and profile. A partial directory is not runnable."""
    try:
        _fresh(plan.run_dir)
        for item in plan.files:
            item.verify(item.source)
        plan.run_dir.mkdir(parents=True, exist_ok=False)
        for item in plan.files:
            destination = plan.run_dir / item.target
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(item.source, destination)
            item.verify(destination)
        for directory in GAME_DIRECTORIES:
            shutil.copytree(plan.game / directory, plan.run_dir / 'game' / directory)
        roaming = plan.run_dir / PROFILE
        settings = ''.join(f'{key} = {value}\n' for key, value in SETTINGS)
        (roaming / 'settings.txt').write_text(settings, encoding='ascii')
        (plan.run_dir / 'plan.json').write_text(
            json.dumps(plan.describe(), ensure_ascii=False, indent=2) + '\n', encoding='utf-8',
        )
    except OSError as problem:
        raise BenchError(f'无法准备私有运行目录 {plan.run_dir}：{problem}') from problem
