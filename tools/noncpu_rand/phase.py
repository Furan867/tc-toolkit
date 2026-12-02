#!python3
"""Resolve the rand-1 diagnostic reads from one captured compile request."""

import re

from evidence import require

WIRE_IDS = (3286169363755268593, 9022927090261873604)
DELAY_IDS = (5822704299877752880, 450984778324228691)
ON_ID = 6015821205592571459
PHASE_FIELDS = ('visible', 'feedback', 'word_memory', 'word_cache', 'boot_memory', 'boot_cache')
COMPONENT = re.compile(r'^ +// (\d+) (com_\w+) (\d+) (?:LATE )?(-?\d+) *$', re.M)


def one(pattern, text):
    matches = re.findall(pattern, text, re.M)
    require(len(matches) == 1, f'unexpected rand-1 SI: {pattern}')
    return matches[0]


def mode(text, name, following):
    return one(rf'^def {name}\([^\n]*\{{\n([\s\S]*?)^\}}\n\s*{following}', text)


def component(text, identity, kind, width):
    comments = list(COMPONENT.finditer(text))
    matches = [index for index, match in enumerate(comments)
               if (match[2], int(match[3]), int(match[4])) == (kind, width, identity)]
    require(len(matches) == 1, f'unexpected rand-1 SI component: {identity}')
    index = matches[0]
    require(index + 1 < len(comments), f'unterminated rand-1 SI component: {identity}')
    return comments[index][1], text[comments[index].end():comments[index + 1].start()]


def wire_offset(refresh, identity, kind, width):
    _, block = component(refresh, identity, kind, width)
    return int(one(rf'store\(#SIMULATION_STATE \+ (\d+), U{width} \(value_id\1\)\)', block))


def delay_offsets(run, refresh, identity, kind, width, comment_width, input_offset):
    index, block = component(run, identity, kind, comment_width)
    u = f'U{width}'
    memory = int(one(rf'let value_{index} = load\(<{u}>, #SIMULATION_STATE \+ (\d+)\)', block))
    cache = int(one(rf'store\(#SIMULATION_STATE \+ (\d+), value_{index}\) // Output cache', block))
    _, refresh_block = component(refresh, identity, kind, comment_width)
    one(rf'let value_id\d+ = load\(<{u}>, #SIMULATION_STATE \+ {cache}\)', refresh_block)
    _, late = component(run, -identity, kind, comment_width)
    one(rf'^ +store\(#SIMULATION_STATE \+ {memory}, {u} '
        rf'\((?:\()?{u} vid{input_offset}\)(?:\))?\) *$', late)
    return memory, cache


def read_layout(source):
    text = source.read_text(encoding='utf-8')
    refresh = mode(text, 'mode_refresh', 'def mode_run')
    run = mode(text, 'mode_run', 'var manual_input_seen')
    state_bytes = int(one(r'memory_clear\(#SIMULATION_STATE, (\d+)\)', text))
    visible = wire_offset(refresh, WIRE_IDS[0], 'com_mux', 32)
    feedback = wire_offset(refresh, WIRE_IDS[1], 'com_xor_word', 32)
    _, on_block = component(refresh, ON_ID, 'com_on', 2)
    on = int(one(r'store\(#SIMULATION_STATE \+ (\d+), U1 \(value_id\1\)\)', on_block))
    word = delay_offsets(run, refresh, DELAY_IDS[0], 'com_delay_line_word', 32, 32, feedback)
    boot = delay_offsets(run, refresh, DELAY_IDS[1], 'com_delay_line_bit', 1, 2, on)
    offsets = dict(zip(PHASE_FIELDS, (visible, feedback, *word, *boot)))
    occupied = set()
    for name, offset in offsets.items():
        span = set(range(offset, offset + (1 if name.startswith('boot_') else 4)))
        require(max(span) < state_bytes and not (span & occupied),
                f'rand-1 SI slot overlaps or lies outside state: {name}')
        occupied.update(span)
    return state_bytes, offsets


def phase_report(receipt, expected, pid, generation):
    require((receipt['pid'], receipt['generation']) == (pid, generation),
            'phase receipt came from another board or PID')
    targets = receipt['targets']
    require([row['target'] for row in targets] == list(range(4)) and
            receipt['pause_refresh_target'] == 3 and receipt['pause_status'] == 0,
            'phase receipt omitted a request or the SDK pause')

    def compare(actual, target):
        want = expected[str(target)]
        previous = expected[str(target - 1)] if target else None
        slots = {
            'word_memory': want['word_state'], 'boot_memory': want['boot_state'],
            'word_cache': previous['word_state'] if previous else 0,
            'boot_cache': previous['boot_state'] if previous else 0,
        }
        wires = {'visible': want['visible'], 'feedback': want['word_state']}
        return {
            'actual': actual,
            'expected': wires | slots,
            'cycle_matches_target': actual['cycle'] == target,
            'wires_match_oracle': all(actual[key] == value for key, value in wires.items()),
            'delay_slots_match_si': all(actual[key] == value for key, value in slots.items()),
        }

    return {
        'targets': [dict(row, oracle_comparison=compare(row['before_explicit_refresh'], row['target']))
                    for row in targets],
        'after_explicit_refresh': compare(receipt['after_explicit_refresh'], 3),
    }


def check_phase_state(report, proof, pid, generation):
    require((proof['pid'], proof['generation']) == (pid, generation) and
            proof['reset_before'] == proof['reset_after'] == -1,
            'phase proof identity or reset differs')
    for row, reading in zip(report['targets'], proof['checkpoints'], strict=True):
        target = row['target']
        compare = row['oracle_comparison']
        actual = compare['actual']
        require(row['sdk_target'] == row['sdk_effective'] == target and
                row['sdk_start'] == target - 1 and row['sdk_slice'] == 0 and
                compare['cycle_matches_target'], f'cycle {target}: SDK target boundary differs')
        require(all(reading[key] == actual[key] for key in ('cycle', 'visible', 'feedback')) and
                reading['stable_frames'] >= 3, f'cycle {target}: phase and wire receipts differ')
        require(compare['delay_slots_match_si'], f'cycle {target}: Delay commit or cache differs')
    after = report['after_explicit_refresh']
    require(after['cycle_matches_target'] and after['wires_match_oracle'] and
            after['delay_slots_match_si'], 'explicit refresh did not expose oracle state at target 3')
