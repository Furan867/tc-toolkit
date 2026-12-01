#!python3
"""Check the 17-record U32 operator batch against the offline RV32IM receipt."""

import argparse
from collections import Counter, defaultdict
import ctypes
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.circuit_graph import parse_archive


KINDS = {
    18: 'com_not_word', 19: 'com_or_word', 20: 'com_and_word', 23: 'com_xor_word',
    26: 'com_equal', 27: 'com_less_u', 28: 'com_less_s',
    33: 'com_lsl', 34: 'com_lsr', 37: 'com_asr',
}
COMPARE_KINDS = {26, 27, 28}
SOURCE_SHA = '959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950'
BASE = 0x18000000000
PAGE_SIZE = 4096
STATE_OFFSET = 17
STRIDE = 8


def require(condition, message):
    if not condition:
        raise ValueError(message)


def prepare(graph, identity):
    nets = {net['id']: net for net in graph['nets']}
    ports = defaultdict(list)
    for port in graph['ports']:
        ports[port['node']].append(port)
    order = {component['node']: component['comment_line']
             for component in graph['source_lines']['components'] if component['mode'] == 'run'}
    family = [node for node in graph['nodes'] if node['kind'] in KINDS]
    eligible = []
    excluded = {}
    for node in family:
        record = node['index']
        require(node['kind_name'] == KINDS[node['kind']], f'M2 kind mismatch at {record}')
        ins = sorted((p for p in ports[record] if p['direction'] == 'in'), key=lambda p: p['pin'])
        outs = [p for p in ports[record] if p['direction'] == 'out']
        require([p['pin'] for p in ins] == list(range(1 if node['kind'] == 18 else 2))
                and [p['pin'] for p in outs] == [0], f'unexpected M2 pins at {record}')
        output_bits = 1 if node['kind'] in COMPARE_KINDS else 32
        if any(p['bits'] != 32 for p in ins) or outs[0]['bits'] != output_bits:
            excluded[record] = 'width'
        elif any(len(nets[p['net']]['drivers']) != 1 or not nets[p['net']]['readers']
                 for p in ins + outs):
            excluded[record] = 'topology'
        else:
            eligible.append((node, ins, outs[0]))
    counts = Counter(node['kind'] for node, _, _ in eligible)
    require(counts == {18: 1, 19: 1, 20: 4, 23: 2, 26: 2, 27: 2, 28: 2,
                       33: 1, 34: 1, 37: 1}, f'wrong family hits: {counts}')
    narrow = dict.fromkeys((176, 284, 352, 357, 370, 429), 'width')
    logic_excluded = {node['index']: excluded[node['index']] for node in family
                      if node['kind'] in (18, 19, 20, 23) and node['index'] in excluded}
    require(logic_excluded == {**narrow, 238: 'topology'}, 'wrong excluded logic records')
    print(f'PASS U32 family hits {dict(sorted(counts.items()))} '
          f'of {len(family)}, excluded {excluded}')
    eligible.sort(key=lambda gate: order[gate[0]['index']])
    outputs = {out['net'] for _, _, out in eligible}
    seeds = sorted({p['net'] for _, ins, _ in eligible for p in ins} - outputs)
    rows = [' '.join(str(identity[key]) for key in (
        'exe_sha256', 'board', 'session', 'pid', 'request_index', 'source_sha256',
    )), f'{len(eligible)} {len(seeds)}', ' '.join(map(str, seeds))]
    edges = set()
    for node, ins, out in eligible:
        record = node['index']
        rows.append(f'{record} {node["kind"]} {node["permanent_id"]} {len(ins) + 1}')
        rows.extend(f'{p["direction"]} {p["pin"]} {p["net"]} {p["bits"]}' for p in [*ins, out])
        for port in ins:
            net = nets[port['net']]
            edges.add((net['drivers'][0][0], record, net['id']))
        net = nets[out['net']]
        edges.update((record, reader, net['id']) for reader, _ in net['readers'])
    print(f'M2 dependency edges (producer, reader, net) {sorted(edges)}')
    return '\n'.join(rows) + '\n', seeds, eligible, edges


def execute(library, fixture, outputs, mutant_record=None):
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.VirtualAlloc.argtypes = (
        ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong,
    )
    kernel.VirtualAlloc.restype = ctypes.c_void_p
    kernel.VirtualFree.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong)
    kernel.VirtualFree.restype = ctypes.c_int
    tick = ctypes.CDLL(str(library)).tc_main
    tick.argtypes = ()
    tick.restype = None
    address = kernel.VirtualAlloc(BASE, PAGE_SIZE, 0x3000, 0x04)
    require(address == BASE, f'cannot allocate U32 fixture page (Win32 {ctypes.get_last_error()})')
    mismatches = []
    try:
        for name, seeds, results in fixture:
            page = bytearray([0xca] * PAGE_SIZE)
            for i, seed in enumerate(seeds):
                struct.pack_into('<I', page, STATE_OFFSET + STRIDE * i, seed)
            ctypes.memmove(address, bytes(page), PAGE_SIZE)
            tick()
            actual = ctypes.string_at(address, PAGE_SIZE)
            words = []
            bits = []
            for (record, width), expected in zip(outputs, results, strict=True):
                if width == 1:
                    observed = (actual[1] >> len(bits)) & 1
                    bits.append(observed if record == mutant_record else expected)
                else:
                    offset = STATE_OFFSET + STRIDE * len(words)
                    observed, = struct.unpack_from('<I', actual, offset)
                    words.append(observed if record == mutant_record else expected)
                if observed != expected:
                    mismatches.append((name, record, expected, observed))
            bits.extend([bits[-1]] * (8 - len(bits)))
            page[1] = sum(bit << i for i, bit in enumerate(bits))
            for i, seed in enumerate(seeds):
                offset = STATE_OFFSET + STRIDE * i
                result = words[i] if i < len(words) else seed
                struct.pack_into('<II', page, offset, result, seed)
            if actual != page:
                offset = next(i for i in range(PAGE_SIZE) if actual[i] != page[i])
                raise ValueError(f'{name}: byte {offset} is {actual[offset]:02x}, '
                                 f'expected {page[offset]:02x}; differences {mismatches}')
            if mutant_record is None:
                print(f'PASS O2 {name} ' + ' '.join(f'{value:08x}' for value in results))
    finally:
        require(kernel.VirtualFree(address, 0, 0x8000), 'cannot free the U32 fixture page')
    return mismatches


def compile_candidate(cli, flags, src):
    obj = src.with_suffix('.obj')
    library = src.with_suffix('.dll')
    subprocess.run([cli, '--src', src, '--obj-out', obj, '--timing'], check=True)
    # The established U32 host supplies thread_exit for the linked candidate.
    subprocess.run(['g++', *flags, '-shared', '-Wl,--export-all-symbols',
                    'native/si/run_u32_divmod_host.cc', obj, '-o', library], check=True)
    return library


def check_mutants(cli, flags, src, fixture, outputs, signed_records, reference):
    source = src.read_text(encoding='utf-8')
    signed_matches = re.finditer(r'S32 \(runv\d+\) < S32 \(runv\d+\)', source)
    signed_163 = dict(zip(signed_records, signed_matches, strict=True))[163]
    (asr,) = re.finditer(r'S32 \(U5 \((runv\d+)\)\)', source)
    for name, record, match, replacement, count in (
        ('signed', 163, signed_163, signed_163[0].replace('S32', 'U64'), 4),
        ('asr', 339, asr, f'S32 ({asr[1]})', 2),
    ):
        receipt = (reference / f'wrong-{name}.log').read_text(encoding='utf-8')
        require(f'FAIL {count} reference mismatches' in receipt, f'wrong {name} negative receipt')
        path = src.with_name(f'wrong-{name}.si')
        mutated = source[:match.start()] + replacement + source[match.end():]
        path.write_text(mutated, encoding='utf-8')
        library = compile_candidate(cli, flags, path)
        mismatches = execute(library, fixture, outputs, record)
        require(len(mismatches) == count and {row[1] for row in mismatches} == {record},
                f'unexpected wrong-{name} differences: {mismatches}')
        print(f'PASS wrong-{name} candidate rejected: {mismatches}')


def check(args):
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    graph = parse_archive(args.archive, 'rv32im')
    inventory = json.loads((args.reference / 'inventory.json').read_text(encoding='utf-8'))
    identity = inventory['request']
    require(graph['request']['si_sha256'] == identity['source_sha256'] == SOURCE_SHA,
            'wrong archive request source')
    require(graph['request']['session_id'] == identity['session']
            and graph['request']['request_index'] == identity['request_index']
            and graph['request']['pid'] == identity['pid'], 'wrong M2 request identity')
    packet, seeds, eligible, edges = prepare(graph, identity)
    outputs = [(node['index'], out['bits']) for node, _, out in eligible]
    records = [record for record, _ in outputs]
    batch = inventory['independent_seed_batches']['u32_logic_and_compare']
    batch_records = set(batch['record_indices'])
    require(len(records) == 17 and set(records) == batch_records, 'wrong U32 batch records')
    seed_nets = set(map(int, batch['input_nets_to_external_records']))
    require(len(seeds) == 13 and set(seeds) == seed_nets, 'wrong U32 batch seed nets')
    internal = sorted(edge for edge in edges
                      if edge[0] in batch_records and edge[1] in batch_records)
    require(internal == [tuple(edge) for edge in batch['internal_edges_producer_consumer_net']]
            == [(399, 400, 846)],
            'wrong internal U32 batch dependency')
    packet_file = work / 'prepared.txt'
    packet_file.write_text(packet, encoding='ascii', newline='\n')
    flags = ['-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2']
    generator = work / 'run_u32_logic_test.exe'
    src = work / 'candidate.si'
    cli = args.cli.resolve()
    for tool in (cli, cli.with_name('LLVM-C.dll')):
        print(f'{hashlib.sha256(tool.read_bytes()).hexdigest()}  {tool}', flush=True)
    subprocess.run(['g++', *flags, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_u32_logic_test.cc', '-o', generator], check=True)
    subprocess.run([generator, packet_file, src], check=True)
    library = compile_candidate(cli, flags, src)
    text = work / 'candidate.text.bin'
    subprocess.run(['objcopy', '-O', 'binary', '-j', '.text', src.with_suffix('.obj'), text],
                   check=True)
    print(f'{hashlib.sha256(text.read_bytes()).hexdigest()}  {text}', flush=True)

    cases_path = args.reference / 'reference/cases.json'
    cases = json.loads(cases_path.read_text(encoding='utf-8'))
    receipt = (args.reference / 'reference.log').read_text(encoding='utf-8')
    require(cases['source_sha256'] == SOURCE_SHA and len(cases['vectors']) == 10
            and 'PASS 17 records, 170 outputs' in receipt,
            'wrong archived compiler receipt')
    reference_columns = [(r['record'], r['kind'], r['inputs'], r['output'], r['bits'])
                         for r in cases['records']]
    prepared_columns = [(node['index'], KINDS[node['kind']], [p['net'] for p in ins],
                         out['net'], out['bits']) for node, ins, out in eligible]
    require(reference_columns == prepared_columns, 'reference columns do not match M2 pins or order')
    require(cases['input_columns'] == [{'net': net, 'bits': 32} for net in seeds],
            'reference input columns do not match the seed nets')
    fixture = [(row['name'], row['inputs'], row['expected']) for row in cases['vectors']]
    require(all(len(inputs) == len(seeds) for _, inputs, _ in fixture),
            'wrong reference input count')
    require(not execute(library, fixture, outputs), 'unexpected U32 reference differences')
    result_count = len(fixture) * len(records)
    print(f'PASS {len(records)} gates / {result_count} O2 results and whole fixture pages')

    # The archived rows never make #400 true. Set only its RHS to the expected #399 result.
    _, inputs, results = fixture[0]
    inputs, results = inputs.copy(), results.copy()
    inputs[seeds.index(566)] = results[records.index(399)]
    results[records.index(400)] = 1
    require(not execute(library, [('399->400 equal', inputs, results)], outputs),
            'wrong #400 equality with #399')
    signed_records = [node['index'] for node, _, _ in eligible if node['kind'] == 28]
    check_mutants(cli, flags, src, fixture, outputs, signed_records, args.reference)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('archive', 'reference', 'cli', 'work'):
        parser.add_argument(f'--{arg}', type=Path, required=True)
    try:
        check(parser.parse_args())
    except (KeyError, OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f'FAIL U32 logic: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
