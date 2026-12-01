#!python3
"""Check four U32 logic templates against the offline RV32IM archive receipt."""

import argparse
from collections import Counter, defaultdict
import ctypes
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.circuit_graph import parse_archive


KINDS = {18: 'com_not_word', 19: 'com_or_word', 20: 'com_and_word', 23: 'com_xor_word'}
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
        if any(p['bits'] != 32 for p in ins + outs):
            excluded[record] = 'width'
        elif any(len(nets[p['net']]['drivers']) != 1 or not nets[p['net']]['readers']
                 for p in ins + outs):
            excluded[record] = 'topology'
        else:
            eligible.append((node, ins, outs[0]))
    counts = Counter(node['kind'] for node, _, _ in eligible)
    require(counts == {18: 1, 19: 1, 20: 4, 23: 2}, f'wrong family hits: {counts}')
    narrow = dict.fromkeys((176, 284, 352, 357, 370, 429), 'width')
    require(excluded == {**narrow, 238: 'topology'},
            f'wrong excluded records: {excluded}')
    print(f'PASS four-family hits {dict(sorted(counts.items()))} '
          f'of {len(family)}, excluded {excluded}')
    eligible.sort(key=lambda gate: order[gate[0]['index']])
    outputs = {out['net'] for _, _, out in eligible}
    seeds = sorted({p['net'] for _, ins, _ in eligible for p in ins} - outputs)
    rows = [' '.join(str(identity[key]) for key in (
        'exe_sha256', 'board', 'session', 'pid', 'request_index', 'source_sha256',
    )), f'{len(eligible)} {len(seeds)}', ' '.join(map(str, seeds))]
    edges = []
    for node, ins, out in eligible:
        record = node['index']
        rows.append(f'{record} {node["kind"]} {node["permanent_id"]} {len(ins) + 1}')
        rows.extend(f'{p["direction"]} {p["pin"]} {p["net"]} {p["bits"]}' for p in [*ins, out])
        for port in ins:
            net = nets[port['net']]
            edges.append([net['drivers'][0][0], record, net['id']])
        net = nets[out['net']]
        edges.extend([record, reader, net['id']] for reader, _ in net['readers'])
    print(f'M2 dependency edges (producer, reader, net) {edges}')
    return '\n'.join(rows) + '\n', seeds, [node['index'] for node, _, _ in eligible], edges


def execute(library, fixture):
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
    try:
        for name, seeds, results in fixture:
            page = bytearray([0xca] * PAGE_SIZE)
            for i, seed in enumerate(seeds):
                struct.pack_into('<I', page, STATE_OFFSET + STRIDE * i, seed)
            ctypes.memmove(address, bytes(page), PAGE_SIZE)
            for i, seed in enumerate(seeds):
                offset = STATE_OFFSET + STRIDE * i
                result = results[i] if i < len(results) else seed
                struct.pack_into('<II', page, offset, result, seed)
            tick()
            actual = ctypes.string_at(address, PAGE_SIZE)
            if actual != page:
                offset = next(i for i in range(PAGE_SIZE) if actual[i] != page[i])
                raise ValueError(f'{name}: byte {offset} is {actual[offset]:02x}, '
                                 f'expected {page[offset]:02x}')
            print(f'PASS O2 {name} ' + ' '.join(f'{value:08x}' for value in results))
    finally:
        require(kernel.VirtualFree(address, 0, 0x8000), 'cannot free the U32 fixture page')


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
    packet, seeds, records, edges = prepare(graph, identity)
    batch = inventory['independent_seed_batches']['u32_logic_and_compare']
    batch_records = set(batch['record_indices'])
    internal = [edge for edge in edges if edge[0] in records and edge[1] in batch_records]
    require(internal == batch['internal_edges_producer_consumer_net'],
            'wrong cross-batch dependency')
    packet_file = work / 'prepared.txt'
    packet_file.write_text(packet, encoding='ascii', newline='\n')
    flags = ['-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2']
    generator = work / 'run_u32_logic_test.exe'
    src = work / 'candidate.si'
    obj = work / 'candidate.obj'
    library = work / 'candidate.dll'
    cli = args.cli.resolve()
    for tool in (cli, cli.with_name('LLVM-C.dll')):
        print(f'{hashlib.sha256(tool.read_bytes()).hexdigest()}  {tool}', flush=True)
    subprocess.run(['g++', *flags, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_u32_logic_test.cc', '-o', generator], check=True)
    subprocess.run([generator, packet_file, src], check=True)
    subprocess.run([cli, '--src', src, '--obj-out', obj, '--timing'], check=True)
    # The established U32 host supplies thread_exit for the linked candidate.
    subprocess.run(['g++', *flags, '-shared', '-Wl,--export-all-symbols',
                    'native/si/run_u32_divmod_host.cc', obj, '-o', library], check=True)
    text = work / 'candidate.text.bin'
    subprocess.run(['objcopy', '-O', 'binary', '-j', '.text', obj, text], check=True)
    print(f'{hashlib.sha256(text.read_bytes()).hexdigest()}  {text}', flush=True)

    cases_path = args.reference / 'reference/cases.json'
    cases = json.loads(cases_path.read_text(encoding='utf-8'))
    receipt = (args.reference / 'reference.log').read_text(encoding='utf-8')
    require(cases['source_sha256'] == SOURCE_SHA and len(cases['vectors']) == 10
            and 'PASS 17 records, 170 outputs' in receipt,
            'wrong archived compiler receipt')
    input_columns = {column['net']: i for i, column in enumerate(cases['input_columns'])}
    output_columns = {record['record']: i for i, record in enumerate(cases['records'])}
    fixture = [(row['name'], [row['inputs'][input_columns[net]] for net in seeds],
                [row['expected'][output_columns[record]] for record in records])
               for row in cases['vectors']]
    execute(library, fixture)
    result_count = len(fixture) * len(records)
    print(f'PASS {len(records)} gates / {result_count} O2 results and whole fixture pages')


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
