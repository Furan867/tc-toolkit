#!python3
"""Identify the private rand-1 save changes made at first Sandbox open."""

from hashlib import sha256
from struct import Struct

from evidence import require
from phase import one

HEADER = Struct('<qIqqBQ')
HEADER_FIELDS = ('custom_id', 'reserved', 'gate', 'delay', 'menu_visible', 'clock_speed')


def decode(path):
    from cramjam import snappy
    from services.si_saved_indexers import _SaveReader, parse_saved_board

    data = path.read_bytes()
    require(data[:1] == b'\x10', f'{path.name}: expected v16 save')
    board = parse_saved_board(path.name, data)
    raw = bytes(snappy.decompress_raw(data[1:]))
    header = dict(zip(HEADER_FIELDS, HEADER.unpack_from(raw)))
    reader = _SaveReader(path.name, raw)
    reader.take(HEADER.size)
    reader.take(reader.count() * 8)
    reader.skip_string()
    reader.take(3)
    reader.skip_string()
    reader.skip_string()
    extras = raw[HEADER.size:reader.offset]
    icon = reader.take(512) if board.custom_id else b''
    start = reader.offset
    count, = reader.read('q')
    ignored = {}
    for component in board.components:
        reader.take(15)
        reader.skip_string()
        reader.skip_string()
        reader.take(8 * reader.count())
        reader.take(27)
        delay_offset = reader.offset
        delay, = reader.read('q')
        gate, = Struct('<q').unpack_from(raw, delay_offset - 8)
        if gate < 0 and delay in (-1, 0):
            ignored[component.permanent_id] = (delay_offset, delay)
        reader.take(2)
        require(reader.count() == reader.count() == 0 and component.custom_id is None,
                f'{path.name}: unexpected rand-1 component save fields')
    require(count == len(board.components) == 16 and len(ignored) > 0,
            f'{path.name}: unexpected rand-1 saved components')
    records = bytearray(raw[start:])
    for offset, _ in ignored.values():
        records[offset - start:offset - start + 8] = b'\0' * 8
    return data, header, extras, icon, bytes(records), ignored


def check_open_save(staged, opened, source):
    old_data, old, old_extra, old_icon, old_records, old_ignored = decode(staged)
    new_data, new, new_extra, new_icon, new_records, new_ignored = decode(opened)
    require(old_ignored.keys() == new_ignored.keys() and old_records == new_records and
            old_extra == new_extra, 'first open changed rand-1 component, wire or metadata records')
    cost_variants = {}
    for identity, (_, old_delay) in old_ignored.items():
        _, new_delay = new_ignored[identity]
        if old_delay != new_delay:
            require((old_delay, new_delay) == (-1, 0), 'unexpected minimum-gate cost rewrite')
            cost_variants[str(identity)] = [old_delay, new_delay]
    if old_data != new_data:
        text = source.read_text(encoding='utf-8')
        require(old['custom_id'] == 0 < new['custom_id'] and not old_icon and
                new_icon == b'\0' * 512, 'unexpected first-open ID or design icon')
        require((old['clock_speed'], new['clock_speed']) == (0, 10_000_000),
                'unexpected first-open clock speed')
        require(all(new[name] == int(one(rf'def get_{name}_score\(\) Int '
                                         r'\{ return (\d+)\s*\}', text))
                    for name in ('gate', 'delay')), 'first-open scores differ from captured SI')
        require(all(old[name] == new[name] for name in ('reserved', 'menu_visible')),
                'unexpected first-open header fields')
    return {
        'staged_sha256': sha256(old_data).hexdigest(),
        'after_open_sha256': sha256(new_data).hexdigest(),
        'header_changes': {name: [old[name], new[name]] for name in old if old[name] != new[name]},
        'icon_bytes': [len(old_icon), len(new_icon)],
        'ignored_delay_field_in_minimum_gate_mode': cost_variants,
    }
