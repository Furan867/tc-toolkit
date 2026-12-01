"""Independent numerical expectations for the archived packing families."""

from dataclasses import dataclass
from itertools import accumulate
import re

from check_run_families import FamilySpec, require


def evaluate_packing(row, inputs):
    input_bits = tuple(port.bits for port in row.inputs)
    values = expected_packing(row.kind, input_bits, tuple(inputs[port.pin] for port in row.inputs))
    return {port.pin: value for port, value in zip(row.outputs, values, strict=True)}


def check_packing_reference(row, body):
    family = PACKING_FAMILIES[row.kind]
    require(len(row.inputs) == (1 if family.split else family.pins)
            and len(row.outputs) == (family.pins if family.split else 1),
            f'#{row.index}: unexpected archived packing arity')
    require(tuple(port.pin for port in row.inputs) == tuple(range(len(row.inputs)))
            and tuple(port.pin for port in row.outputs) == tuple(range(len(row.outputs))),
            f'#{row.index}: unexpected archived packing pin order')
    definitions = [re.match(r'var vid(\d+) = U(\d+)\b', line) for line in body]
    publications = [(int(match[1]), int(match[2])) for match in definitions if match]
    input_bits = tuple(port.bits for port in row.inputs)
    output_bits = packing_output_bits(row.kind, input_bits)
    expected = [(port.net, bits)
                for port, bits in zip(row.outputs, output_bits, strict=True)]
    require(publications == expected and len(body) == len(expected) + (family.split and family.lane_bits == 1),
            f'#{row.index}: unexpected archived packing publications')
    referenced = {int(net) for net in re.findall(r'\bvid(\d+)\b', '\n'.join(body))}
    require(referenced == {port.net for port in row.inputs + row.outputs if port.net > 1},
            f'#{row.index}: archived packing source or destination differs from ports')


@dataclass(frozen=True)
class PackingFamily:
    name: str
    pins: int
    lane_bits: int
    split: bool = False


PACKING_FAMILIES = {
    16: PackingFamily('com_maker_bit_8', 8, 1),
    17: PackingFamily('com_splitter_bit_8', 8, 1, split=True),
    47: PackingFamily('com_splitter_word_2', 2, 32, split=True),
    97: PackingFamily('com_maker_word_4', 4, 8),
    98: PackingFamily('com_maker_word_8', 8, 8),
    99: PackingFamily('com_splitter_word_4', 4, 8, split=True),
    109: PackingFamily('com_splitter_bit_2', 2, 1, split=True),
    110: PackingFamily('com_splitter_bit_4', 4, 1, split=True),
    111: PackingFamily('com_maker_bit_2', 2, 1),
    114: PackingFamily('com_concatenator_2', 2, 0),
    115: PackingFamily('com_concatenator_4', 4, 0),
    116: PackingFamily('com_concatenator_8', 8, 0),
}


EXPECTED_PACKING_COUNTS = {
    16: 10, 17: 1, 47: 1, 97: 3, 98: 10, 99: 2, 109: 2, 110: 4, 111: 1,
    114: 12, 115: 2, 116: 4,
}


def expected_packing(kind, input_bits, values):
    family = PACKING_FAMILIES[kind]
    if family.split:
        radix = 2 ** family.lane_bits
        word, = values
        return tuple(word // radix ** pin % radix for pin in range(family.pins))
    widths = (family.lane_bits,) * family.pins if family.lane_bits else input_bits
    radices = tuple(2 ** bits for bits in widths)
    weights = (1, *accumulate(radices[:-1], lambda lhs, rhs: lhs * rhs))
    return (sum(value % radix * weight
                for value, radix, weight in zip(values, radices, weights, strict=True)),)


def wrong_packing(kind, input_bits, values):
    family = PACKING_FAMILIES[kind]
    if family.split:
        if input_bits == (0,):
            return expected_packing(kind, input_bits, (1,))
        return expected_packing(kind, input_bits, values)[::-1]
    if len(set(values)) == 1:
        # For a broadcast, dropping the low lane distinguishes an omitted contribution.
        return expected_packing(kind, input_bits, (0, *values[1:]))
    return expected_packing(kind, input_bits[::-1], values[::-1])


def packing_output_bits(kind, input_bits):
    family = PACKING_FAMILIES[kind]
    if family.split:
        return (family.lane_bits,) * family.pins
    return (family.lane_bits * family.pins or sum(input_bits),)


FAMILIES = {kind: FamilySpec(family.name, evaluate_packing, check_packing_reference)
            for kind, family in PACKING_FAMILIES.items()}
