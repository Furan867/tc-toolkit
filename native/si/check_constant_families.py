"""RV32IM constant-family configuration and independent run expectations."""

import re
from struct import unpack_from

from check_run_families import FamilySpec, PLAN_SHA256, SavedConstant, ports_by
from services.si_archive import Rejected, RunPort, component
from services.si_saved_indexers import SavedComponentBindings, read_archived_saved_boards


SI_LABELS = {1: 'com_off', 2: 'com_on', 46: 'com_constant', 90: 'com_static_value'}
EXPECTED_COUNTS = {1: 4, 2: 10, 46: 40, 90: 13}


def require(condition, reason):
    if not condition:
        raise Rejected(reason)


def read_config(archive, saves: SavedComponentBindings, index, ports, by_net):
    kind, _ = component(archive.records[index])
    pins = {port.pin: port for port in ports if port.direction == 'out'}
    expected = {0, 1} if kind == 90 else {0}
    require(len(ports) == len(expected) and pins.keys() == expected,
            'unsupported constant family port shape')
    output = pins[0]
    require(output.net > 1 and 1 <= output.bits <= 64, 'unsupported constant output')
    raw = archive.records[index]
    word_size, = unpack_from('<q', raw, 0xe0)
    config_length, = unpack_from('<Q', raw, 0xa8)
    saved = saves.component(index)
    if kind in (1, 2):
        require(config_length == 0 and not saved.settings and output.bits == saved.bits == 1,
                'unexpected bit constant configuration or width')
        return SavedConstant(word_size, config_length, kind - 1)
    require(config_length == 1 and word_size == saved.bits,
            'saved constant configuration length or record word size mismatch')
    if kind == 46:
        require(len(saved.settings) == 1 and output.bits == word_size,
                'saved constant settings or output width mismatch')
        return SavedConstant(word_size, config_length, saved.settings[0])
    require(kind == 90 and not saved.settings and output.bits == 64,
            'unsupported static value settings or output width')
    # A v16 custom instance records the override under the child's saved ID.
    parent = saves.parent(index)
    settings = [bits for child, bits in parent.custom_explicit_word_sizes
                if child == saved.permanent_id]
    require(len(settings) == 1, 'missing or ambiguous parent static value override')
    setting, = settings
    shape = pins[1]
    require(shape.net > 1 and shape.net != output.net and shape.bits == setting,
            'parent static value override differs from shape pin width')
    peers = [peer for peer in by_net[shape.net] if peer != shape]
    require(len(peers) == 1 and peers[0].direction == 'in' and peers[0].pin in (1, 2)
            and peers[0].bits == setting and component(archive.records[peers[0].record_index])[0] == 117,
            'static value shape pin does not exclusively feed static indexer configuration')
    return SavedConstant(word_size, config_length, setting)


def prepare_constants(archive, run_dir, records):
    saves = SavedComponentBindings(read_archived_saved_boards(run_dir, archive, PLAN_SHA256),
                                   archive.records)
    by_net = ports_by(archive, 'net')
    configs = {}
    for row in records:
        try:
            config = read_config(archive, saves, row.index, (*row.inputs, *row.outputs), by_net)
        except Rejected as error:
            raise Rejected(f'#{row.index}: {error}') from error
        if row.kind in (46, 90):
            configs[row.index] = config
    return configs


def observed_outputs(row):
    return tuple(port for port in row.outputs if port.pin == 0)


def setting(row):
    if row.kind in (1, 2):
        return row.kind - 1
    require(row.saved_constant is not None, f'#{row.index}: missing constant configuration')
    return row.saved_constant.setting


def expected_value(value: int, output: RunPort) -> int:
    return value % (1 << output.bits)


def evaluate(row, inputs):
    require(not inputs, f'#{row.index}: unexpected constant input')
    output, = observed_outputs(row)
    return {output.pin: expected_value(setting(row), output)}


def reference_check(row, body):
    output, = observed_outputs(row)
    value = setting(row)
    require(len(body) == 1, f'#{row.index}: expected a single constant publication, got {body!r}')
    prefix = rf'var vid{output.net} = U{output.bits} '
    if row.kind == 46:
        match = re.fullmatch(prefix + r'\(\s*(-?\d+) & 0b(1+)\)', body[0])
        require(match and len(match[2]) == output.bits,
                f'#{row.index}: original constant publication has wrong cast or mask: {body[0]}')
        require(int(match[1]) % (1 << 64) == value % (1 << 64),
                f'#{row.index}: original constant literal differs from saved setting: {body[0]}')
    else:
        match = re.fullmatch(prefix + r'(-?\d+)', body[0])
        require(match, f'#{row.index}: original constant publication has wrong value form: {body[0]}')
    require(int(match[1]) % (1 << output.bits) == expected_value(value, output),
            f'#{row.index}: original constant publication differs from numerical expectation: {body[0]}')


FAMILIES = {
    kind: FamilySpec(label, evaluate, reference_check, observed_outputs, prepare_constants)
    for kind, label in SI_LABELS.items()
}
