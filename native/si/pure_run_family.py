"""RV32IM request 2 pure operations and independent numerical expectations."""

from dataclasses import replace
import re

from check_run_families import FamilySpec
from services.si_archive import Rejected


PURE_LABELS = {
    1: 'com_off',
    2: 'com_on',
    3: 'com_not_bit',
    4: 'com_and_bit',
    7: 'com_or_bit',
    8: 'com_or_3_bit',
    9: 'com_nor_bit',
    10: 'com_xor_bit',
    18: 'com_not_word',
    19: 'com_or_word',
    20: 'com_and_word',
    23: 'com_xor_word',
    26: 'com_equal',
    27: 'com_less_u',
    28: 'com_less_s',
    42: 'com_mux',
}
PURE_INPUT_COUNTS = {kind: 2 for kind in PURE_LABELS} | {
    1: 0, 2: 0, 3: 1, 8: 3, 18: 1, 42: 3,
}


def check_reference(row, body):
    expected_inputs = tuple(range(PURE_INPUT_COUNTS[row.kind]))
    if tuple(port.pin for port in row.inputs) != expected_inputs or tuple(
            port.pin for port in row.outputs) != (0,):
        raise Rejected(f'#{row.index}: unexpected pure family pin shape')
    expected = [reference_line(row.kind, row.inputs, row.outputs[0])]
    if body != expected:
        raise Rejected(f'#{row.index}: reference body {body!r} != {expected!r}')


def evaluate(row, inputs):
    output, = row.outputs
    values = tuple(inputs[port.pin] for port in row.inputs)
    return {output.pin: numerical_result(row.kind, values, output.bits)}


def reference_line(kind, inputs, output):
    """Reconstruct the expected archived spelling independently of the graph."""
    def typed(port, bits):
        value = f'vid{port.net}' if port.net != 1 else '0x0'
        return f'(U{bits} {value})'

    bits = 1 if kind == 26 else output.bits
    if kind in (1, 2):
        value = str(kind - 1)
    elif kind == 3:
        value = f'(U1 ~{typed(inputs[0], 1)})'
    elif kind == 18:
        value = f'~{typed(inputs[0], bits)}'
    elif kind in (4, 7, 8, 9, 10, 19, 20, 23):
        op = {4: '&', 7: '|', 8: '|', 9: '|', 10: '^', 19: '|', 20: '&', 23: '^'}[kind]
        pair = f' {op} '.join(typed(port, bits) for port in inputs)
        if kind == 9:
            value = f'~({pair})'
        elif kind in (19, 20, 23):
            value = f'({pair})'
        else:
            value = pair
    elif kind == 26:
        width = max(port.bits for port in inputs)
        lhs, rhs = (typed(port, width) for port in inputs)
        value = f'({lhs} == {rhs})'
    elif kind in (27, 28):
        cast = 'U64' if kind == 27 else 'S32'
        lhs, rhs = (f'{cast} ({typed(port, 32)})' for port in inputs)
        value = f'({lhs} < {rhs})'
    elif kind == 42:
        def arm(port):
            if port.net == 1 or port.bits == bits:
                return typed(port, bits)
            return f'(U{bits} ({typed(port, min(port.bits, bits))}))'

        select, false, true = inputs
        value = f'{typed(select, 1)} & 1 == 0 ? {arm(false)} : {arm(true)}'
    else:
        raise ValueError(f'unknown pure family kind {kind}')
    return f'var vid{output.net} = U{bits} {value}'


def numerical_result(kind, inputs, output_bits):
    """Return a value computed from pin data without evaluating SI or graph operations."""
    def signed(word):
        return word if word < 2**31 else word - 2**32

    if kind in (1, 2):
        result = kind - 1
    elif kind in (3, 18):
        result = ~inputs[0]
    elif kind in (4, 20):
        result = inputs[0] & inputs[1]
    elif kind in (7, 19):
        result = inputs[0] | inputs[1]
    elif kind == 8:
        result = inputs[0] | inputs[1] | inputs[2]
    elif kind == 9:
        result = ~(inputs[0] | inputs[1])
    elif kind in (10, 23):
        result = inputs[0] ^ inputs[1]
    elif kind == 26:
        result = int(inputs[0] == inputs[1])
    elif kind == 27:
        result = int(inputs[0] < inputs[1])
    elif kind == 28:
        result = int(signed(inputs[0]) < signed(inputs[1]))
    elif kind == 42:
        select, false, true = inputs
        result = false if select == 0 else true
    else:
        raise ValueError(f'unknown pure family kind {kind}')
    return result % 2**output_bits


def wrong_signed(source):
    """Replace both signed casts in each emitted signed comparison."""
    return re.subn(r'S32 \((runv\d+)\) < S32 \((runv\d+)\)',
                   r'U32 (\1) < U32 (\2)', source)


def wrong_mux_polarity(source):
    """Reverse the condition without altering either arm or its conversion."""
    return re.subn(r'(runv\d+) != 0 \? (runv\d+) : (runv\d+)',
                   r'\1 == 0 ? \2 : \3', source)


FAMILIES = {kind: FamilySpec(label, evaluate, check_reference)
            for kind, label in PURE_LABELS.items()}


def check_mutants(work, cli, selection, source, families):
    from check_run_families import build_and_run, expected_outputs, input_vectors

    def signed_as_unsigned(row, inputs):
        return evaluate(replace(row, kind=27), inputs)

    def reversed_mux(row, inputs):
        return evaluate(row, {0: inputs[0], 1: inputs[2], 2: inputs[1]})

    for name, kind, mutate, oracle in (
            ('wrong-signed', 28, wrong_signed, signed_as_unsigned),
            ('wrong-mux-polarity', 42, wrong_mux_polarity, reversed_mux)):
        targeted = sum(row.kind == kind for row in selection.records)
        if not targeted:
            continue
        modified, replacements = mutate(source)
        if replacements != targeted:
            raise Rejected(f'{name}: mutated {replacements} of {targeted} emitted actions')
        mutant = {**families, kind: replace(families[kind], evaluate=oracle)}
        distinguished = set()
        for _, values in input_vectors(selection.external):
            good = expected_outputs(selection, values, families)
            wrong = expected_outputs(selection, values, mutant)
            distinguished.update(port.record_index for port, normal, altered in zip(
                selection.output_ports, good, wrong, strict=True) if normal != altered)
        if not distinguished.intersection(row.index for row in selection.records if row.kind == kind):
            raise Rejected(f'{name}: numerical vectors do not distinguish the mutation')
        build_and_run(work, cli, selection, name, modified, mutant)
        print(f'PASS {name}: {len(distinguished)} output records differ from the original oracle')
