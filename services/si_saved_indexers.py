"""Recover component settings from digest-bound archived circuit saves."""

from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path, PurePosixPath
from struct import Struct, unpack_from

from .si_archive import Rejected, RunArchive, component, sha


@dataclass(frozen=True)
class SavedComponent:
    kind: int
    position: tuple[int, int, int]
    permanent_id: int
    settings: tuple[int, ...]
    bits: int
    custom_id: int | None
    custom_explicit_word_sizes: tuple[tuple[int, int], ...] = ()
    text: bytes = b''


@dataclass(frozen=True)
class SavedBoard:
    name: str
    custom_id: int
    dependencies: tuple[int, ...]
    components: tuple[SavedComponent, ...]


@dataclass(frozen=True)
class SavedStaticIndexer:
    record_index: int
    permanent_id: int
    lsb_offset: int


class _SaveReader:
    def __init__(self, name: str, payload: bytes):
        self.name = name
        self.payload = payload
        self.offset = 0

    def take(self, size: int) -> bytes:
        end = self.offset + size
        if size < 0 or end > len(self.payload):
            raise Rejected(f'{self.name}: truncated save at byte {self.offset}')
        data = self.payload[self.offset:end]
        self.offset = end
        return data

    def read(self, fmt: str) -> tuple:
        layout = Struct('<' + fmt)
        return layout.unpack(self.take(layout.size))

    def count(self) -> int:
        return self.read('H')[0]

    def skip_string(self) -> None:
        self.take(self.count())


def parse_saved_board(name: str, data: bytes) -> SavedBoard:
    # save_monger v15 and v16 share this component layout.
    if not data or data[0] not in (15, 16):
        raise Rejected(f'{name}: unsupported circuit save version')
    try:
        from cramjam import DecompressionError, snappy
    except ImportError as error:
        raise Rejected(f'{name}: cramjam is required to decode this circuit save') from error
    try:
        payload = bytes(snappy.decompress_raw(data[1:]))
    except (ValueError, DecompressionError) as error:
        raise Rejected(f'{name}: cannot decode circuit save: {error}') from error
    reader = _SaveReader(name, payload)
    custom_id, = reader.read('q')
    reader.read('IqqBQ')
    dependencies = tuple(reader.read('q')[0] for _ in range(reader.count()))
    reader.skip_string()
    reader.read('BH')
    reader.skip_string()
    reader.skip_string()
    if custom_id:
        reader.take(512)
    count, = reader.read('q')
    if not 0 <= count <= len(payload) // 50:
        raise Rejected(f'{name}: invalid saved component count {count}')
    components = []
    for _ in range(count):
        kind, x, y, rotation, permanent_id = reader.read('HhhBq')
        reader.skip_string()
        text = reader.take(reader.count())
        settings = reader.read(f'{reader.count()}q')
        _, _, bits, _, _, _, _, _ = reader.read('qhqBqqBB')
        for _ in range(reader.count()):
            reader.read('qq')
            reader.skip_string()
            reader.read('qq')
        for _ in range(reader.count()):
            reader.skip_string()
            reader.skip_string()
        child_id = None
        explicit_word_sizes = ()
        if kind == 78:
            child_id, = reader.read('q')
            explicit_word_sizes = tuple(reader.read('qq') for _ in range(reader.count()))
        components.append(SavedComponent(kind, (x, y, rotation), permanent_id,
                                         settings, bits, child_id, explicit_word_sizes, text))
    count, = reader.read('q')
    if not 0 <= count <= len(payload) // 9:
        raise Rejected(f'{name}: invalid saved wire count {count}')
    for _ in range(count):
        reader.read('B')
        reader.skip_string()
        reader.read('hh')
        while reader.count() & 0x1fff:
            pass
    if reader.offset != len(payload):
        raise Rejected(f'{name}: trailing circuit save bytes')
    return SavedBoard(name, custom_id, dependencies, tuple(components))


def _checked_bytes(path: Path, expected_sha256: str) -> bytes:
    try:
        data = path.read_bytes()
    except OSError as error:
        raise Rejected(f'{path}: {error}') from error
    if sha(data) != expected_sha256:
        raise Rejected(f'{path}: artifact SHA-256 mismatch')
    return data


def read_archived_saved_boards(run_dir: Path, archive: RunArchive,
                               plan_sha256: str) -> tuple[SavedBoard, ...]:
    """Read the staged saves identified by a reviewed plan and this request's receipt."""
    plan_path = run_dir / 'plan.json'
    try:
        plan = json.loads(_checked_bytes(plan_path, plan_sha256))
        receipt = json.loads((run_dir / 'request/collect.json').read_bytes())
        if (receipt['session_id'], receipt['pid'], receipt['exe_sha256'],
                receipt['compiler_sha256']) != (archive.session_id, archive.pid,
                                                archive.exe_sha256, archive.compiler_sha256):
            raise Rejected(f'{plan_path}: capture receipt does not match request')
        if (plan['exe']['sha256'], plan['compiler']['sha256']) != (
                archive.exe_sha256, archive.compiler_sha256):
            raise Rejected(f'{plan_path}: build does not match request')
        boards = []
        for part in (plan['board'], *plan['assets']):
            target = PurePosixPath(part['target'])
            if target.name != 'circuit.data':
                continue
            if target.is_absolute() or '..' in target.parts or 'schematics' not in target.parts:
                raise Rejected(f'{plan_path}: invalid staged circuit path {target}')
            name = '/'.join(target.parts[target.parts.index('schematics') + 1:])
            data = _checked_bytes(run_dir.joinpath(*target.parts), part['sha256'])
            boards.append(parse_saved_board(name, data))
        return tuple(boards)
    except (OSError, KeyError, TypeError, UnicodeError, json.JSONDecodeError) as error:
        raise Rejected(f'{plan_path}: invalid archived save plan or receipt: {error}') from error


class SavedComponentBindings:
    """Match runtime instances by parent chain, geometry and XORed permanent ID."""

    def __init__(self, boards: tuple[SavedBoard, ...], records: tuple[bytes, ...]):
        self._records = records
        self._by_custom_id = {board.custom_id: board for board in boards}
        if len(self._by_custom_id) != len(boards):
            raise Rejected('duplicate custom identifier in staged circuit saves')
        roots = [board for board in boards if board.name.startswith('architecture/')]
        if len(roots) != 1:
            raise Rejected('missing or ambiguous architecture root save')
        self._root, = roots
        self._by_runtime_id = defaultdict(list)
        for index, raw in enumerate(records):
            self._by_runtime_id[component(raw)[1]].append(index)
        self._bindings: dict[int, tuple[SavedBoard, SavedComponent]] = {}

    def component(self, index: int) -> SavedComponent:
        if not 0 <= index < len(self._records):
            raise Rejected(f'#{index}: missing runtime record')
        return self._bind(index, frozenset())[1]

    def parent(self, index: int) -> SavedComponent:
        if not 0 <= index < len(self._records):
            raise Rejected(f'#{index}: missing runtime record')
        parent_id, = unpack_from('<q', self._records[index], 0x10)
        return self.component(self._parent_index(index, parent_id))

    def _parent_index(self, index: int, parent_id: int) -> int:
        parents = self._by_runtime_id.get(parent_id, ())
        if not parent_id or len(parents) != 1 or component(self._records[parents[0]])[0] != 78:
            raise Rejected(f'#{index}: missing or ambiguous custom parent {parent_id}')
        return parents[0]

    def _bind(self, index: int, active: frozenset[int]) -> tuple[SavedBoard, SavedComponent]:
        if index in self._bindings:
            return self._bindings[index]
        if index in active:
            raise Rejected(f'#{index}: cyclic saved component parent chain')
        raw = self._records[index]
        kind, permanent_id = component(raw)
        parent_id, = unpack_from('<q', raw, 0x10)
        board = self._root
        if parent_id:
            owner, parent = self._bind(self._parent_index(index, parent_id), active | {index})
            if (parent.custom_id not in owner.dependencies
                    or parent.custom_id not in self._by_custom_id):
                raise Rejected(f'#{index}: missing staged custom dependency {parent.custom_id}')
            board = self._by_custom_id[parent.custom_id]
        position = unpack_from('<hhB', raw, 2)
        matches = [item for item in board.components if item.kind == kind
                   and item.position == position]
        if len(matches) != 1 or matches[0].permanent_id != permanent_id ^ parent_id:
            raise Rejected(f'#{index}: saved component identity mismatch in {board.name}')
        saved, = matches
        if kind == 78 and saved.custom_id != unpack_from('<q', raw, 0x188)[0]:
            raise Rejected(f'#{index}: saved custom identifier mismatch')
        self._bindings[index] = board, saved
        return self._bindings[index]


def saved_static_indexers(boards: tuple[SavedBoard, ...], records: tuple[bytes, ...],
                          indices: set[int]) -> dict[int, SavedStaticIndexer]:
    bindings = SavedComponentBindings(boards, records)
    result = {}
    for index in sorted(indices):
        saved = bindings.component(index)
        raw = records[index]
        kind, permanent_id = component(raw)
        if kind != 101:
            raise Rejected(f'#{index}: wrong kind for saved static-indexer binding')
        count, = unpack_from('<Q', raw, 0xa8)
        output_bits, = unpack_from('<q', raw, 0xe0)
        if len(saved.settings) != count or count != 1 or saved.bits != output_bits:
            raise Rejected(f'#{index}: saved static-indexer settings or width mismatch')
        result[index] = SavedStaticIndexer(index, permanent_id, saved.settings[0])
    return result
