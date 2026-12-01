#!python3
"""Reference expressions and numeric oracles for archived add, mul and decoder pins."""

from check_run_families import FamilySpec, Rejected, mask, require


ADD = 30
MUL = 31
DECODER_2 = 44
DECODER_3 = 45


def output_value_bits(kind, pin):
    if kind == ADD and pin in (0, 1):
        return (32, 1)[pin]
    if kind == MUL and pin == 0:
        return 64
    if ((kind == DECODER_2 and 0 <= pin < 4)
            or (kind == DECODER_3 and 0 <= pin < 8)):
        return 1
    return None


def _shape(row):
    inputs = tuple(port.bits for port in row.inputs)
    outputs = tuple(port.bits for port in row.outputs)
    require(row.phase == 'early'
            and [port.pin for port in row.inputs] == list(range(len(inputs)))
            and [port.pin for port in row.outputs] == list(range(len(outputs))),
            f'#{row.index}: unexpected arithmetic pins or phase')
    require(all(port.net > 1 for port in row.outputs),
            f'#{row.index}: unexpected output net')
    require(all(port.net > 1 or (row.kind == ADD and port.pin == 2
                                and port.net == 1 and port.bits == 0)
                for port in row.inputs), f'#{row.index}: unexpected disconnected pin')
    if row.kind == ADD:
        require(inputs[:2] == (32, 32) and len(inputs) == 3
                and inputs[2] == int(row.inputs[2].net > 1)
                and len(outputs) == 2 and outputs[0] == 32 and outputs[1] in (1, 2),
                f'#{row.index}: unexpected add pin widths')
    elif row.kind == MUL:
        require(inputs == (64, 64) and outputs == (64,),
                f'#{row.index}: unexpected mul pin widths')
    else:
        has_inhibit = row.kind == DECODER_3
        require(inputs == ((3, 1) if has_inhibit else (2,))
                and len(outputs) == (8 if has_inhibit else 4)
                and all(width in (1, 2) for width in outputs),
                f'#{row.index}: unexpected decoder pin widths')


def evaluate(row, inputs):
    if row.kind == ADD:
        carry, data = divmod(inputs[0] + inputs[1] + inputs[2], 1 << 32)
        return {0: data, 1: carry}
    if row.kind == MUL:
        return {0: inputs[0] * inputs[1] & mask(64)}
    decoded = 0 if inputs.get(1, 0) else (1 << inputs[0])
    return {port.pin: (decoded >> port.pin) & 1 for port in row.outputs}


def _check_reference(row, body, *, refresh):
    _shape(row)
    inputs = row.inputs

    def load(pin):
        port = inputs[pin]
        if refresh:
            return f'load(<U{port.bits}>, #SIMULATION_STATE + {port.net})'
        return f'(U{port.bits} vid{port.net})'

    def publish(port, width, value):
        net = port.net
        if not refresh:
            return [f'var vid{net} = U{width} {value}']
        let = f'let value_id{net} = {value}'
        store = f'store(#SIMULATION_STATE + {net}, U{width} (value_id{net}))'
        expected = [let, store]
        if port.bits != 2:
            mirror = net + (width + 7) // 8
            expected.append(f'store(#SIMULATION_STATE + {mirror}, U{width} (value_id{net}))')
        return expected

    if row.kind == ADD:
        sum_name = f'sum_{row.index}'
        carry = (f'({load(2)})' if inputs[2].net > 1 else '0x0')
        expected = [f'let {sum_name}_1 = U33 {load(0)}',
                    f'let {sum_name}_2 = U33 {load(1)}',
                    f'let {sum_name} = ((U33 (U32 {carry}) & 1) + '
                    f'{sum_name}_1 + {sum_name}_2)']
        expected.extend(publish(row.outputs[0], 32, sum_name))
        expected.extend(publish(row.outputs[1], 1, f'({sum_name} >> 32)'))
    elif row.kind == MUL:
        expected = publish(row.outputs[0], 64, f'({load(0)} * {load(1)})')
    else:
        address = f'val{row.index}'
        if row.kind == DECODER_2:
            expected = [f'var {address} = {load(0)}']
        else:
            inhibit = f'(({load(1)}) & 1)'
            expected = [f'var {address} = (({inhibit} == 1) ? 8 : U8 ({load(0)} & 0b111))']
        for port in row.outputs:
            term = f'(U64 ({address} == {port.pin}))'
            expected.extend(publish(port, 1, term))
    lane = 'refresh' if refresh else 'run'
    require(body == expected, f'#{row.index}: {lane} body {body!r} != {expected!r}')


def check_run_reference(row, body):
    _check_reference(row, body, refresh=False)


def check_refresh_reference(row, body):
    _check_reference(row, body, refresh=True)


def check_mutants(work, cli, selection, source, families):
    from check_run_families import compile_fixture, expected_outputs, run_state_page

    for name, before, after, kind, pin, count in (
            ('wrong-carry-bit', ' >> 32)', ' >> 31)', ADD, 1, 7),
            ('wrong-inhibit-sentinel', 'U8 (8)', 'U8 (0)', DECODER_3, 0, 1)):
        require(source.count(before) == count, f'{name}: missing or ambiguous mutation target')
        targets = [f'#{row.index} pin {pin}: ' for row in selection.records if row.kind == kind]
        dll = compile_fixture(work, cli, name, source.replace(before, after))
        try:
            run_state_page(dll, selection, name,
                           lambda values: expected_outputs(selection, values, families))
        except Rejected as error:
            require(any(target in str(error) for target in targets),
                    f'{name}: unexpected mutant failure: {error}')
            print(f'PASS rejected O2 mutation: {error}', flush=True)
        else:
            raise Rejected(f'{name}: numerical oracle accepted the mutation')


FAMILIES = {
    ADD: FamilySpec('com_add', evaluate, check_run_reference),
    MUL: FamilySpec('com_mul', evaluate, check_run_reference),
    DECODER_2: FamilySpec('com_decoder_2', evaluate, check_run_reference),
    DECODER_3: FamilySpec('com_decoder_3', evaluate, check_run_reference),
}
