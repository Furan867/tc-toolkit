#!python3
"""Verify a private rand-1 visit and score its registered sampling window."""

import argparse
import ast
from hashlib import sha256
import importlib.util
import json
import math
from pathlib import Path
import re
from statistics import median
import sys

KINDS = {
    'com_on': 2, 'com_not_bit': 3, 'com_delay_line_bit': 13,
    'com_xor_word': 23, 'com_lsl': 33, 'com_lsr': 34, 'com_mux': 42,
    'com_constant': 46, 'com_delay_line_word': 55, 'com_probe_wire_word': 85,
}
SIGNAL_SINKS = (('visible', 7803192818612041812), ('feedback', 5822704299877752880))
TARGETS = (0, 1, 2, 3, 1048576, 4294967294, 4294967295, 4294967296)
FIRST_SLOT = 15
LAST_SLOT = 45
SLOT_SLACK = 0.15
PAIRS = ('AB', 'BA', 'AB', 'BA')
COMPONENT_ROW = re.compile(r'^\s*//\s+\d+\s+(com_\w+)\s+\d+\s+(-?\d+)\s*$', re.M)
COMPONENT_COUNT = re.compile(r'def get_component_count\(\) Int \{\s*return (\d+)\s*\}')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def load(path):
    return json.loads(path.read_text(encoding='utf-8'))


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def endpoints(points):
    return tuple(sorted(tuple(point) for point in points))


def load_fixture(fixture):
    for line in (fixture / 'SHA256SUMS').read_text(encoding='ascii').splitlines():
        expected, name = line.split(' *', 1)
        require(digest(fixture / name) == expected, f'fixture changed: {name}')
    components = load(fixture / 'topology.json')
    wires = []
    inventory = (fixture / 'sandbox-inventory.log').read_text(encoding='utf-8')
    for wire in re.findall(r'^\d+ \d+ (\[.*\])$', inventory, re.M):
        points = ast.literal_eval(wire)
        require(len(points) == 2, 'fixture contains an unregistered multi-vertex wire')
        wires.append(endpoints(points))
    require(len(components) == 16 and len(wires) == 38, 'fixture counts changed')
    expected = load(fixture / 'expected.json')['checkpoints']
    return components, wires, expected


def check_source(source, components):
    counts = COMPONENT_COUNT.findall(source)
    require(counts == [str(len(components))], 'request SI component count differs')
    expected = {(row['kind'], row['id']) for row in components}
    actual = {(kind, abs(int(pid))) for kind, pid in COMPONENT_ROW.findall(source)
              if int(pid) != 0}
    require(actual == expected,
            f'request SI component identities differ: missing {expected - actual}, '
            f'extra {actual - expected}')


def check_board(board, components, pid):
    require(board['pid'] == pid and board['generation'] > 0, 'wrong SDK board identity')
    expected = {(row['id'], KINDS[row['kind']], *row['pos']) for row in components}
    actual = [tuple(row) for row in board['components']]
    require(len(actual) == len(expected) and set(actual) == expected,
            'SDK board component identities differ from the pinned save')

    wires = {endpoints(points) for points in board['wires']}
    parents = {}

    def root(point):
        while point != parents[point]:
            parents[point] = parents[parents[point]]
            point = parents[point]
        return point

    for first, last in wires:
        if first == last:
            continue
        parents.setdefault(first, first)
        parents.setdefault(last, last)
        parents[root(last)] = root(first)

    def pin_net(point, component_id):
        at = tuple(point)
        require(at in parents, f'SDK wire topology: missing {component_id} pin {at}')
        return root(at)

    drivers = {}
    for row in components:
        for point in row['output_pins']:
            net = pin_net(point, row['id'])
            require(net not in drivers, f'SDK wire topology: multiple drivers on net {net}')
            drivers[net] = row['id']

    by_id = {row['id']: row for row in components}
    for row in components:
        for point, source in zip(row['input_pins'], row['input_ids'], strict=True):
            net = pin_net(point, row['id'])
            require(drivers.get(net) == source,
                    f'SDK wire topology: wrong source at {row["id"]} pin {point}')

    channels = board['channels']
    require(len(channels) == len(SIGNAL_SINKS), 'missing probe or feedback channel')
    for channel, (name, sink) in zip(channels, SIGNAL_SINKS, strict=True):
        pin, = by_id[sink]['input_pins']
        source, = by_id[sink]['input_ids']
        first, last = ends = endpoints(channel['ends'])
        require((channel['name'], channel['source_id'], channel['sink_id']) == (name, source, sink)
                and first != last and ends in wires and root(first) == root(tuple(pin)),
                f'SDK {name} channel is not on its source-to-sink net')
    require(all(row['bits'] == 32 and type(row['offset']) is int and row['offset'] >= 0
                for row in channels) and abs(channels[0]['offset'] - channels[1]['offset']) >= 4,
            'SDK supplied absent, overlapping or non-32-bit channels')
    return board['generation']


def check_state(proof, expected, pid, generation):
    require(proof['pid'] == pid and proof['generation'] == generation,
            'state came from another board or PID')
    rows = proof['checkpoints']
    require([row['cycle'] for row in rows] in (list(TARGETS[:4]), list(TARGETS)),
            'state targets differ')
    require(proof['reset_before'] == proof['reset_after'] == -1,
            'reset did not return cycle to -1')
    for row in rows:
        cycle = row['cycle']
        oracle = expected[str(cycle)]
        actual = row['visible'], row['feedback']
        want = oracle['visible'], oracle['word_state']
        require(actual == want and row['stable_frames'] >= 3,
                f'cycle {cycle}: SDK ({actual}, {row["stable_frames"]} frames), '
                f'oracle {want}')


def score(samples, pid, generation, oracle=None):
    require(samples['pid'] == pid and samples['generation'] == generation,
            'samples came from another board or PID')
    rows = samples['rows']
    require([row['slot'] for row in rows] == list(range(1, LAST_SLOT + 1)),
            'missing or duplicate fixed sampling slots')
    require(all(math.isfinite(row['t']) and 0 <= row['t'] - row['slot'] <= SLOT_SLACK
                and 0 <= row['read_span'] <= 0.01 and row['cycle'] >= 0 for row in rows),
            'fixed slots missed or cycle read invalid')
    require(all(a['cycle'] < b['cycle'] for a, b in zip(rows, rows[1:])),
            'cycle stopped or went backwards')
    paused = samples['paused']
    require(paused['cycle'] >= rows[-1]['cycle'] and paused['stable_frames'] >= 3
            and samples['reset_cycle'] == -1, 'pause or reset receipt failed')
    if oracle is not None:
        expected = oracle.expected(paused['cycle'])
        require((paused['visible'], paused['feedback']) ==
                (expected['visible'], expected['word_state']),
                f'paused cycle {paused["cycle"]}: real output or feedback differs')
    kept = rows[FIRST_SLOT - 1:LAST_SLOT]
    require(all(math.isfinite(row['hz']) and row['hz'] > 0
                and math.isfinite(row['phase']) for row in kept),
            'nonpositive or nonfinite frequency in fixed window')
    phases = [row['phase'] for row in kept]
    require(len(set(phases)) >= 25 and phases == sorted(phases),
            'too few fresh frequency publications in fixed window')
    first, last = kept[0], kept[-1]
    epoch = last['t'] - first['t']
    published = median(row['hz'] for row in kept)
    measured = (last['cycle'] - first['cycle']) / epoch
    target = samples['clock_target_millihz']
    require(type(target) is int and target > 0, 'invalid game clock target')
    ceiling = min(target, 10**13) / 1000
    return {'median_hz': published, 'cycle_hz': measured, 'clock_target_hz': ceiling,
            'publisher_fraction_of_target': published / ceiling,
            'cycle_fraction_of_target': measured / ceiling,
            'first': first, 'last': last, 'seconds': epoch, 'sample_count': len(kept)}


def compare_pairs(aa, ab):
    keys = ('median_hz', 'cycle_hz')
    require(len(aa) == 4 and len(ab) == 4, 'four A/A and four A/B pairs required')
    require(tuple(pair['order'] for pair in ab) == PAIRS, 'unregistered A/B order')
    output = {}
    for key in keys:
        def differences(pairs):
            return [pair['second'][key] / pair['first'][key] - 1 for pair in pairs]

        control = differences(aa)
        absolute = max(map(abs, control))
        require(absolute <= 0.05, f'A/A {key} above 5%; diagnose before A/B')
        band = max(0.02, absolute)
        variants = differences(ab)
        gains = [value if pair['order'] == 'AB' else 1 / (1 + value) - 1
                 for value, pair in zip(variants, ab, strict=True)]
        output[key] = {'noise_band': band, 'pair_gains': gains,
                       'median_gain': median(gains),
                       'positive_pairs': sum(value > 0 for value in gains),
                       'nonregressing_pairs': sum(value >= -band for value in gains)}
    return output


def load_oracle(fixture):
    spec = importlib.util.spec_from_file_location('rand_oracle', fixture / 'rand_oracle.py')
    require(spec is not None and spec.loader is not None, 'cannot load pinned oracle')
    oracle = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(oracle)
    return oracle


def inspect_first_visit(run, components):
    visits = load(run / 'visits.json')
    require(len(visits) == 1, 'the run must contain one first Sandbox visit')
    first = visits[0]
    pid = first['pid']
    require(first['visit'] == 1 and first['board'] == 'sandbox'
            and first['status'] == 'compiled' and first['level_events'] >= 1,
            'first board visit did not produce a new compile and JIT')
    capture = run / 'capture'
    require(not (capture / 'failed.txt').exists(), 'recorder reported capture failure')
    stems = [('compile', 'si'), ('jit', 'bin')]
    paths = []
    for kind, extension in stems:
        names = first[f'fresh_{"compiles" if kind == "compile" else "jits"}']
        records = list(capture.glob(f'{kind}-*.json'))
        require(len(records) == 1 and names == [records[0].name],
                f'expected exactly one {kind} receipt')
        metadata = load(records[0])
        require(metadata['pid'] == pid and metadata['entry'] == first['entry']
                and records[0].name == f'{kind}-{metadata["seq"]:06d}.json',
                f'{kind} identity differs from first-visit receipt')
        paths.append(records[0].with_suffix('.' + extension))
    source, loaded = paths
    require(first['source'] == source.name and first['source_sha256'] == digest(source)
            and first['loaded_artifact'] == loaded.name
            and first['loaded_artifact_sha256'] == digest(loaded),
            'first visit digest or file differs from the capture')
    blob = loaded.read_bytes()
    require(0 <= first['entry'] < len(blob)
            and source.with_suffix('.bin').read_bytes() == blob,
            'compiled and loaded bytes or entry differ')
    check_source(source.read_text(encoding='utf-8'), components)
    return {'pid': pid, 'source': first['source_sha256'],
            'jit': first['loaded_artifact_sha256'], 'entry': first['entry']}


def inspect_visit(fixture, run):
    components, _, expected = load_fixture(fixture)
    result = inspect_first_visit(run, components)
    pid = result['pid']
    binding_path = run / 'binding.json'
    if binding_path.is_file():
        binding = load(binding_path)
        require(binding['pid'] == pid, 'binding diagnostic came from another PID')
        require(binding['error'] is None,
                f'SDK binding failed at {binding["error"]}. See {binding_path}')
    generation = check_board(load(run / 'board.json'), components, pid)
    result['generation'] = generation
    state = load(run / 'state.json')
    check_state(state, expected, pid, generation)
    result['semantic_targets'] = [row['cycle'] for row in state['checkpoints']]
    if (run / 'samples.json').is_file():
        result['readings'] = score(load(run / 'samples.json'), pid, generation,
                                   load_oracle(fixture))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fixture', type=Path, required=True)
    parser.add_argument('command', choices=('preflight', 'inspect'))
    parser.add_argument('--run', type=Path)
    args = parser.parse_args()
    if args.command == 'preflight':
        components, wires, _ = load_fixture(args.fixture)
        result = {'components': len(components), 'wires': len(wires),
                  'targets': TARGETS, 'fixed_window': [FIRST_SLOT, LAST_SLOT], 'order': PAIRS}
    else:
        require(args.run is not None, '--run is required to inspect a visit')
        result = inspect_visit(args.fixture, args.run)
    print(json.dumps(result, indent=2, allow_nan=False))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError) as error:
        sys.exit(f'rand-1 acceptance: {error}')
