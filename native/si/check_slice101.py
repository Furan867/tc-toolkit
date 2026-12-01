#!python3
"""Check the first 50 archived kind 101 slices and synthetic width/offset boundaries."""

import argparse
from collections import defaultdict
import ctypes
from dataclasses import replace
from hashlib import sha256
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from services.circuit_graph import COMPONENT
from services.si_archive import component, export_run_archive


AUDIT_SHA = 'f6b4f2e89caf375f09c748bc89178b399751fab427c52c8e8035f56df58af1d0'
CASES_SHA = '252ded67c80adc7305a602dd865d2bc747a1f3972e15e13d89ef9b0f84bbd83e'
BASE = 0x18000000000
PAGE_SIZE = 4096
OUTPUT_BASE = 128
FLAGS = ['-std=c++20', '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-O2']


def require(condition, message):
    if not condition:
        raise ValueError(message)


def checked_bytes(path, expected):
    data = path.read_bytes()
    require(sha256(data).hexdigest() == expected, f'wrong artifact SHA-256: {path}')
    return data


def swap_settings(audit, boards, predicted):
    board, left, left_chain, _ = predicted[90]
    right_board, right, right_chain, _ = predicted[91]
    require(board == right_board and left_chain == right_chain == (7,)
            and left.settings == (0,) and right.settings == (15,), 'unexpected swap anchors')
    payload = bytearray(board.payload)
    a = slice(left.settings_start, left.settings_start + 8)
    b = slice(right.settings_start, right.settings_start + 8)
    payload[a], payload[b] = payload[b], payload[a]
    mutant = audit['parse_board'](board.name, b'\x10' + bytes(
        audit['snappy'].compress_raw(bytes(payload)),
    ))
    return boards | {mutant.custom_id: mutant}


def order_for(archive, indices):
    start, stop = archive.run_span
    order = []
    for text in archive.source[start:stop].decode().splitlines():
        match = COMPONENT.fullmatch(text)
        if not match or int(match[1]) not in indices:
            continue
        index = int(match[1])
        require(match[2] == 'com_static_indexer' and ' LATE ' not in text
                and component(archive.records[index]) == (101, int(match[4])),
                f'wrong run action at {index}')
        order.append(index)
    require(len(order) == len(indices) and set(order) == indices, 'wrong slice101 action order')
    return order


def packet(archive, predicted, order):
    identity = (archive.exe_sha256, archive.board, archive.session_id, archive.pid,
                archive.request_index, archive.source_sha256)
    rows = [identity, (len(order),)]
    by_record, by_net = defaultdict(list), defaultdict(list)
    for port in archive.ports:
        by_record[port.record_index].append(port)
        by_net[port.net].append(port)
    seeds, outputs = set(), set()
    for index in order:
        raw = archive.records[index]
        kind, permanent = component(raw)
        out_bits, = struct.unpack_from('<q', raw, 0xe0)
        size, pointer = struct.unpack_from('<QQ', raw, 0xa8)
        data, = [port for port in by_record[index] if port.direction == 'in']
        output, = [port for port in by_record[index] if port.direction == 'out']
        _, saved, parent_chain, _ = predicted[index]
        parent_id = component(archive.records[parent_chain[-1]])[1] if parent_chain else 0
        saved_runtime_id = saved.permanent_id ^ parent_id
        offset, = saved.settings
        require(kind == 101 and data.pin == output.pin == 0 and data.bits == 32
                and data.net > 1 and output.net > 1 and data.net != output.net
                and output.bits == out_bits == saved.bits and out_bits in (1, 8)
                and 0 <= offset <= 32 - out_bits and size == 1,
                f'unsupported archived slice101 shape at #{index}')
        for pin in (data, output):
            peers = by_net[pin.net]
            require(sum(port.direction == 'out' for port in peers) == 1
                    and any(port.direction == 'in' for port in peers)
                    and all(port.bits == pin.bits for port in peers),
                    f'unsupported net {pin.net} for #{index}')
        seeds.add(data.net)
        outputs.add(output.net)
        rows.append((index, kind, permanent, out_bits, size, pointer,
                     index, saved_runtime_id, offset, data.pin, data.net, data.bits,
                     output.pin, output.net, output.bits))
    require(len(outputs) == len(order) and not (seeds & outputs), 'wrong slice101 boundary')
    return rows, sorted(seeds)


def write_packet(path, rows):
    path.write_text('\n'.join(' '.join(map(str, row)) for row in rows) + '\n', encoding='ascii')


def check_rejections(generator, work, rows):
    byte_row = next(i for i, row in enumerate(rows[2:], 2) if row[0] == 40)
    bit_row = next(i for i, row in enumerate(rows[2:], 2) if row[0] == 90)
    tests = (
        (byte_row, 6, 90, 'binding identity mismatch'),
        (byte_row, 7, 0, 'binding identity mismatch'),
        (byte_row, 4, 0, 'unsupported saved static indexer record fields'),
        (byte_row, 11, 0, 'unsupported net width'),
        (byte_row, 11, 65, 'unsupported net width'),
        (byte_row, 3, 16, 'unsupported saved static indexer shape'),
        (bit_row, 14, 65, 'unsupported net width'),
    )
    path = work / 'rejected.txt'
    for row_index, field, replacement, diagnostic in tests:
        bad = rows.copy()
        values = list(bad[row_index])
        values[field] = replacement
        bad[row_index] = values
        write_packet(path, bad)
        run = subprocess.run([generator, path], capture_output=True, text=True, timeout=20)
        require(run.returncode != 0 and not run.stdout and diagnostic in run.stderr,
                f'wrong rejection for field {field}={replacement}: {run.stderr}')
        print(f'PASS rejected field {field}={replacement}: {diagnostic}')


def emitted_program(region, expressions, seeds):
    source = [f'const #TEST_BASE = Ptr {BASE:#x}', 'run_sim: while true {']
    for i, net in enumerate(seeds):
        prefix = 'runin' if region else 'vid'
        source.append(f'let {prefix}{net} = load(<U32>, #TEST_BASE + {4 * i})')
    source.extend(region)
    for i, expression in enumerate(expressions):
        source.append(f'store(#TEST_BASE + {OUTPUT_BASE + 4 * i}, U32 ({expression}))')
    source.extend(('break', '}'))
    return '\n'.join(source) + '\n'


def build_arm(work, cli, arm, program):
    source = work / f'{arm}.si'
    obj = work / f'{arm}.obj'
    dll = work / f'{arm}.dll'
    source.write_text(program, encoding='ascii', newline='\n')
    subprocess.run([cli, '--src', source, '--obj-out', obj, '--timing'], check=True, timeout=30)
    subprocess.run(['g++', *FLAGS, '-shared', '-Wl,--export-all-symbols',
                    'native/si/run_u32_divmod_host.cc', obj, '-o', dll], check=True, timeout=30)
    return dll


def execute(library, vectors, seeds, order, mutant=False, word='I', output_base=OUTPUT_BASE):
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.VirtualAlloc.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong)
    kernel.VirtualAlloc.restype = ctypes.c_void_p
    kernel.VirtualFree.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong)
    kernel.VirtualFree.restype = ctypes.c_int
    tick = ctypes.CDLL(str(library)).tc_main
    tick.argtypes = ()
    tick.restype = None
    address = kernel.VirtualAlloc(BASE, PAGE_SIZE, 0x3000, 0x04)
    try:
        require(address == BASE, f'cannot allocate fixture page: Win32 {ctypes.get_last_error()}')
        mismatches = []
        for name, inputs, expected in vectors:
            page = bytearray([0xa5] * PAGE_SIZE)
            struct.pack_into(f'<{len(seeds)}{word}', page, 0, *inputs)
            ctypes.memmove(address, bytes(page), PAGE_SIZE)
            tick()
            actual_page = ctypes.string_at(address, PAGE_SIZE)
            actual = struct.unpack_from(f'<{len(order)}{word}', actual_page, output_base)
            target = list(expected)
            if mutant:
                left, right = order.index(90), order.index(91)
                target[left], target[right] = target[right], target[left]
            for record, got, want, original in zip(order, actual, target, expected, strict=True):
                require(got == want, f'{library.stem} {name} #{record}: {got:#x} != {want:#x}')
                if got != original:
                    mismatches.append((name, record, original, got))
            struct.pack_into(f'<{len(order)}{word}', page, output_base, *target)
            require(actual_page == page, f'{library.stem} {name}: changed surrounding bytes')
        require({record for _, record, _, _ in mismatches} == ({90, 91} if mutant else set()),
                'swap did not isolate the expected records')
        print(f'PASS {library.stem} {len(order)} x {len(vectors)} outputs and whole fixture pages')
        for name, record, original, got in mismatches:
            print(f'SWAP {name} #{record}: original={original} swapped={got}')
    finally:
        if address:
            require(kernel.VirtualFree(address, 0, 0x8000), 'cannot free fixture page')


def check_width_and_offset_boundaries(work, cli, generator, rows):
    # #11 and #49 exercise the archive's arithmetic through isolated boundary nets.
    cases = (
        (11, 5, 8, -2, 0xff, 0x7c),
        (49, 64, 32, 32, 0xfedcba9876543210, 0xfedcba98),
        (700, 7, 1, 0, 0x42, 0),
        (701, 32, 8, 31, 0x80000000, 1),
        (702, 5, 8, 5, 0x1f, 0),
        (703, 5, 8, 8, 0x1f, 0x1f),
        (704, 8, 5, -5, 0xff, 0),
        (705, 8, 5, -8, 0xff, 0x1f),
        (706, 1, 64, -63, 1, 1 << 63),
        (707, 64, 1, 63, 1 << 63, 1),
        (708, 64, 64, -64, 0x8000000000000001, 0x8000000000000001),
        (709, 64, 64, 64, 0x8000000000000001, 0x8000000000000001),
        (710, 64, 64, -(1 << 63), 0x123456789abcdef0, 0x123456789abcdef0),
        (711, 64, 64, (1 << 63) - 1, 0x123456789abcdef0, 0x123456789abcdef0),
        (712, 32, 64, 32, 0x87654321, 0x87654321),
        (713, 32, 64, -32, 0x87654321, 0x8765432100000000),
    )
    output_base = 512
    original_count = rows[1][0]
    order = [case[0] for case in cases]
    scratch_nets = [(10000 + i, 20000 + i) for i in range(len(cases))]
    good_rows = [*rows[:2]]
    for case, (data_net, out_net) in zip(cases, scratch_nets, strict=True):
        index, in_width, out_width, offset, _, _ = case
        good_rows.append((index, 101, index, out_width, 1, 0, index, index, offset,
                          0, data_net, in_width, 0, out_net, out_width))
    good_rows.extend(rows[2 + len(cases):])
    seeds = {row[10]: row[11] for row in good_rows[2:]}
    require(8 * len(seeds) <= output_base, 'boundary fixture overlaps output page')
    provided = {nets[0]: case[4] for case, nets in zip(cases, scratch_nets, strict=True)}
    inputs = [provided.get(net, 0) for net in seeds]
    expected = [case[5] for case in cases]
    wrong_rows = good_rows.copy()
    wrong_row = list(wrong_rows[2])
    wrong_row[8] = -wrong_row[8]
    wrong_rows[2] = tuple(wrong_row)
    wrong_expected = [0x7, *expected[1:]]
    for arm, packet_rows, values in (('boundaries', good_rows, expected),
                                     ('wrong-direction', wrong_rows, wrong_expected)):
        path = work / f'{arm}.prepared'
        write_packet(path, packet_rows)
        emitted = subprocess.run([generator, path], check=True, capture_output=True, text=True,
                                 timeout=20).stdout.splitlines()
        mappings = dict(tuple(map(int, line.split())) for line in emitted[:original_count])
        program = [f'const #TEST_BASE = Ptr {BASE:#x}', 'run_sim: while true {']
        for i, (net, width) in enumerate(seeds.items()):
            program.append(f'let runin{net} = U{width} (load(<U64>, #TEST_BASE + {8 * i}))')
        program.extend(emitted[original_count:])
        for i, record in enumerate(order):
            program.append(f'store(#TEST_BASE + {output_base + 8 * i}, U64 runv{mappings[record]})')
        program.extend(('break', '}'))
        library = build_arm(work, cli, arm, '\n'.join(program) + '\n')
        execute(library, [(arm, inputs, values)], seeds, order, word='Q', output_base=output_base)
        for index, value, baseline in zip(order, values, expected, strict=True):
            if arm == 'boundaries' or value != baseline:
                print(f'{arm} #{index}: {value:#x}')


def check(main_tree, work, cli):
    work.mkdir(parents=True, exist_ok=False)
    evidence = main_tree / 'tmp/shared-run/slice-followup-szoQq9/slice101-offline'
    audit_copy = work / 'audit.py'
    audit_copy.write_bytes(checked_bytes(evidence / 'audit.py', AUDIT_SHA))
    audit = runpy.run_path(str(audit_copy))
    cases_path = (main_tree / 'tmp/shared-run/slice-oracle-review-4z1GfZ'
                  / 'independent/cases.json')
    cases = json.loads(checked_bytes(cases_path, CASES_SHA))
    run_dir = main_tree / 'tmp/si-feedback/rv32im-v6-02'
    archive = export_run_archive(run_dir / 'request', board='rv32im', request_index=2)
    for field in ('session_id', 'pid', 'request_index', 'generate_sha256', 'source_sha256',
                  'exe_sha256', 'compiler_sha256'):
        require(cases['request'][field] == getattr(archive, field), f'wrong request {field}')
    indices = {row['record_index'] for row in cases['records'] if row['kind'] == 101}
    require(len(indices) == 50, 'wrong cohort size')
    order = order_for(archive, indices)
    boards = audit['metadata'](run_dir, archive)
    sourceless = replace(archive, source=b'')
    predicted = audit['predict'](boards, sourceless)
    mutant = audit['predict'](swap_settings(audit, boards, predicted), sourceless)
    require(len(predicted) == 132 and mutant.keys() == predicted.keys()
            and {i for i in predicted if predicted[i][-1] != mutant[i][-1]} == {90, 91},
            'unexpected saved-board mutation scope')
    rows, seeds = packet(sourceless, predicted, order)
    swapped, swapped_seeds = packet(sourceless, mutant, order)
    paired_rows = list(zip(rows[2:], swapped[2:], strict=True))
    require(seeds == swapped_seeds
            and {row[0] for row, other in paired_rows if row != other} == {90, 91}
            and all(row[:8] == other[:8] and row[9:] == other[9:] for row, other in paired_rows),
            'wrong packet mutation')

    generator = work / 'run_slice101_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_slice101_test.cc', '-o', generator], check=True, timeout=60)
    check_rejections(generator, work, rows)
    programs = {}
    for arm, packet_rows in (('candidate', rows), ('swapped', swapped)):
        path = work / f'{arm}.prepared'
        write_packet(path, packet_rows)
        emitted = subprocess.run([generator, path], check=True, capture_output=True, text=True,
                                 timeout=20).stdout.splitlines()
        mappings = [tuple(map(int, line.split())) for line in emitted[:len(order)]]
        require([index for index, _ in mappings] == order, 'emitter changed observed action order')
        programs[arm] = emitted_program(emitted[len(order):],
                                        [f'runv{value}' for _, value in mappings], seeds)

    # The original statements enter only the reference program and independent comparison.
    observed = audit['observations'](archive, COMPONENT)
    source_lines = archive.source.decode().splitlines()
    expressions = []
    for index in order:
        actual, line = observed[index]
        require(actual == predicted[index][-1], f'saved configuration differs from SI at #{index}')
        prefix = f'var vid{actual[2]} = '
        text = source_lines[line - 1].strip()
        require(text.startswith(prefix), f'wrong reference statement at #{index}')
        expressions.append(text.removeprefix(prefix))
    programs['reference'] = emitted_program([], expressions, seeds)
    input_columns = {row['net']: i for i, row in enumerate(cases['input_columns'])}
    output_columns = {row['record_index']: i for i, row in enumerate(cases['records'])}
    vectors = [(row['name'], [row['inputs'][input_columns[net]] for net in seeds],
                [row['expected'][output_columns[index]] for index in order])
               for row in cases['vectors']]
    require(len(vectors) == 35 and len(seeds) * 4 <= OUTPUT_BASE, 'wrong fixture dimensions')
    for tool in (cli, cli.with_name('LLVM-C.dll')):
        print(f'{sha256(tool.read_bytes()).hexdigest()}  {tool}', flush=True)
    for arm in ('reference', 'candidate', 'swapped'):
        library = build_arm(work, cli, arm, programs[arm])
        execute(library, vectors, seeds, order, arm == 'swapped')
    check_width_and_offset_boundaries(work, cli, generator, rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('main', 'work', 'cli'):
        parser.add_argument(f'--{arg}', type=Path, required=True)
    args = parser.parse_args()
    try:
        check(args.main.resolve(), args.work.resolve(), args.cli.resolve())
    except (AssertionError, OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        print(f'FAIL slice101: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
