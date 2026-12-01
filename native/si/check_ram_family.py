#!python3
"""Execute the reviewed RV32IM RAM cohort against archived SI offline."""

import argparse
from contextlib import contextmanager
import ctypes
from dataclasses import replace
from pathlib import Path
import re
import struct
import subprocess

from check_run_families import (
    BASE, CLI_SHA256, FLAGS, LEGACY_FAMILIES, LLVM_SHA256, PAGE_SIZE, compile_fixture, fixture_page, fixture_tick,
    observed_order, reference_body, require,
)
from services.circuit_graph import COMPONENT
from services.si_archive import Rejected, component, export_run_archive, sha
from services.si_port_bindings import PortBindings, RequestIdentity


LOAD, STORE, RAM = 54, 56, 118
CORE = {1, 25, 28, 3, 5, 54, 56, 55, 290}
OBSERVE = 3504
RAM_BASE = BASE + 0x10000000
SPACING = 0x10000000


def raw_word(archive, index, offset):
    return struct.unpack_from('<Q', archive.records[index], offset)[0]


def inputs_and_buses(archive, order):
    kinds = {index: component(archive.records[index])[0] for index in order}
    active_ports = [p for p in archive.ports if p.record_index in kinds and p.bits
                    and not (kinds[p.record_index] == LOAD and p.direction == 'out' and p.pin == 1)
                    and not (kinds[p.record_index] == STORE and (p.pin == 4 or p.direction == 'out'))]
    local = {p.net for p in active_ports if p.direction == 'out'}
    external = {p.net: p.bits for p in active_ports if p.direction == 'in' and p.net not in local}
    load_nets = sorted({p.net for p in active_ports if p.direction == 'out' and kinds[p.record_index] == LOAD})
    buses = {net: [index for index in order if any(
        p.net == net and p.record_index == index and p.direction == 'out' for p in active_ports)]
        for net in load_nets}
    return external, buses


def prepared(archive, order, external, buses):
    ports = [p for p in archive.ports if p.record_index in order]
    records = {index: component(archive.records[index]) for index in order}
    loads = [index for index, (kind, _) in records.items() if kind == LOAD]
    data = ['prepared_run 1', 'identity ' + ' '.join(map(str, (
        archive.exe_sha256, archive.board, archive.session_id, archive.pid,
        archive.request_index, archive.source_sha256))), 'observed_region', f'records {len(records)}']
    data.extend(f'{index} {kind} {permanent}' for index, (kind, permanent) in records.items())
    data.append(f'ports {len(ports)}')
    data.extend(f'{p.record_index} {p.direction} {p.pin} {p.net} {p.bits}' for p in ports)
    data.append(f'slots {len(loads)}')
    data.extend(f'{index} {raw_word(archive, index, 0x70)}' for index in loads)
    data.append(f'actions {len(order)}')
    data.extend(f'{index} early' for index in order)
    for index, (kind, _) in records.items():
        offsets = ((0x138, 0x140) if kind == RAM else
                   (0x128, 0x118, 0xe0, 0x70, 0x78) if kind in (LOAD, STORE) else ())
        data.extend(str(raw_word(archive, index, offset)) for offset in offsets)
    data.extend(str(raw_word(archive, index, 0xe0)) for index in loads)
    data.append(f'external {len(external)}')
    data.extend(map(str, external))
    data.append(f'ram_buses {len(buses)}')
    for net, drivers in buses.items():
        data.append(f'{net} drivers {len(drivers)} ' + ' '.join(map(str, drivers)))
    return '\n'.join([*data, 'end', ''])


def refresh_blocks(archive):
    lines = archive.source[slice(*archive.refresh_span)].decode('utf-8').splitlines()
    actions = [(int(match[1]), i) for i, line in enumerate(lines)
               if (match := COMPONENT.fullmatch(line))]
    ends = [*(position for _, position in actions[1:]), len(lines)]
    return {index: [line.strip() for line in lines[position + 1:stop] if line.strip()]
            for (index, position), stop in zip(actions, ends, strict=True)}


def audit_archive(archive, order, buses, run, refresh):
    source = archive.source.decode('utf-8')
    for index in order:
        kind, permanent = component(archive.records[index])
        if kind == RAM:
            require(not run[index] and not refresh[index], f'#{index} RAM action is not empty')
            address = raw_word(archive, index, 0x148)
            require(re.search(rf'^const #DATA_{permanent}\s*= Ptr {address}\b', source, re.M),
                    f'#{index} RAM data pointer disagrees with declaration')
        elif kind in (LOAD, STORE):
            region = raw_word(archive, index, 0x128)
            region_kind, ram_id = component(archive.records[region])
            size = raw_word(archive, index, 0x118)
            require(region_kind == RAM and region in order and size == raw_word(archive, region, 0x138)
                    and f'#DATA_{ram_id}' in '\n'.join(run[index])
                    and re.search(rf'& {size - 1}\b', '\n'.join(run[index])),
                    f'#{index} RAM ID or address mask disagrees with emitted source')
            if kind == LOAD:
                cache = raw_word(archive, index, 0x70)
                bits = raw_word(archive, index, 0xe0)
                require(f'store(#SIMULATION_STATE + {cache}, value_{index}) // Output cache' in run[index]
                        and f'load(<U{bits}>, #SIMULATION_STATE + {cache})' in '\n'.join(refresh[index])
                        and refresh[index][0].startswith(f'load_port_{index} = '),
                        f'#{index} lacks matching cache or refresh replay evidence')
            else:
                require(not refresh[index], f'#{index} store refresh unexpectedly has effects')
    for net, drivers in buses.items():
        require(f'if vid{net} > and_field_id{net} {{' in run[drivers[-1]]
                and f'let zid{net} = vid{net} >= and_field_id{net}' in run[drivers[-1]],
                f'net {net} settlement missing')


def fixture_source(archive, order, external, buses, region, refresh):
    regions = [index for index in order if component(archive.records[index])[0] == RAM]
    loads = [index for index in order if component(archive.records[index])[0] == LOAD]
    replay = [line for index in order for line in refresh[index]]
    settings = tuple(dict.fromkeys(re.findall(r'set_setting\((sim_\w+),', '\n'.join(replay))))
    lines = [f'const #SIMULATION_STATE = Ptr {BASE:#x}',
             f'const #RUN_OBSERVE = Ptr {BASE + OBSERVE:#x}']
    for ordinal, index in enumerate(regions):
        _, permanent = component(archive.records[index])
        lines.append(f'const #DATA_{permanent} = Ptr {RAM_BASE + ordinal * SPACING:#x}')
    lines.extend(f'var load_port_{index} = 0' for index in loads)
    lines.extend(f'const #{name.upper()} = {i}' for i, name in enumerate(settings))
    lines.extend(['def set_setting(key: Int, value: U64) None {',
                  'store(#RUN_OBSERVE + 224 + key * 8, value)', '}',
                  'def halt() None { store(#RUN_OBSERVE + 144, U8 1) }',
                  'run_sim: while true {'])
    for net, width in external.items():
        lines.append(f'let runin{net} = load(<U{width}>, #SIMULATION_STATE + {net})')
        lines.append(f'let vid{net} = runin{net}')
    lines.extend(region)
    for ordinal, index in enumerate(loads):
        lines.append(f'store(#RUN_OBSERVE + {152 + ordinal * 8}, U64 load_port_{index})')
    lines.extend(re.sub(r'\b(sim_\w+)\b', lambda match: '#' + match[1].upper(), line) for line in replay)
    for ordinal, index in enumerate(loads):
        lines.append(f'store(#RUN_OBSERVE + {304 + ordinal * 8}, U64 load_port_{index})')
    lines.extend(['break', '}'])
    return '\n'.join(lines) + '\n'


@contextmanager
def ram_pages(archive, order):
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.VirtualAlloc.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong)
    kernel.VirtualAlloc.restype = ctypes.c_void_p
    kernel.VirtualFree.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong)
    kernel.VirtualFree.restype = ctypes.c_int
    regions = [index for index in order if component(archive.records[index])[0] == RAM]
    reservations = []
    pages = {}
    try:
        for ordinal, index in enumerate(regions):
            base = RAM_BASE + ordinal * SPACING
            size = raw_word(archive, index, 0x138)
            reservation = kernel.VirtualAlloc(base - 0x10000, size + 0x20000, 0x2000, 0x04)
            require(reservation == base - 0x10000, f'cannot reserve fixture RAM #{index}')
            reservations.append(reservation)
            local = {-PAGE_SIZE, 0, (size - 1) & -PAGE_SIZE, size & -PAGE_SIZE}
            if not raw_word(archive, index, 0x140):
                # The archived descending store casts the wrapped U32 offset to Int.
                distant = base + (1 << 32) - 0x10000
                reservation = kernel.VirtualAlloc(distant, 0x20000, 0x2000, 0x04)
                require(reservation == distant, f'cannot reserve wrapped store offset for RAM #{index}')
                reservations.append(reservation)
                local.update({(1 << 32) - PAGE_SIZE, 1 << 32})
            for offset in sorted(local):
                require(kernel.VirtualAlloc(base + offset, PAGE_SIZE, 0x1000, 0x04) == base + offset,
                        f'cannot commit fixture RAM #{index} page {offset}')
            pages[index] = base, local
        yield pages
    finally:
        for address in reservations:
            require(kernel.VirtualFree(address, 0, 0x8000), 'cannot release fixture RAM')


def put(page, offset, width, value):
    size = (width + 7) // 8
    page[offset:offset + size] = value.to_bytes(size, 'little')


def get(page, offset, width):
    return int.from_bytes(page[offset:offset + (width + 7) // 8], 'little')


def ram_bytes(pages, region, offset, width):
    return bytes(pages[region, byte & -PAGE_SIZE][byte % PAGE_SIZE]
                 for byte in range(offset, offset + width // 8))


def ram_write(pages, region, offset, width, value):
    for byte, data in enumerate(value.to_bytes(width // 8, 'little'), offset):
        pages[region, byte & -PAGE_SIZE][byte % PAGE_SIZE] = data


def expected(archive, order, buses, inputs, initial_ram):
    pins = {(p.record_index, p.direction, p.pin): p for p in archive.ports}
    initial_ram = {key: bytearray(data) for key, data in initial_ram.items()}
    drivers = {}
    caches = {}
    offsets = {}
    for index in order:
        kind, _ = component(archive.records[index])
        if kind not in (LOAD, STORE, 25):
            continue
        read = lambda pin: inputs.get(pins[index, 'in', pin].net, 0)
        enabled = read(0) != 0
        if kind == 25:
            drivers[index] = read(1) if enabled else None
            continue
        region = raw_word(archive, index, 0x128)
        size = raw_word(archive, region, 0x138)
        forward = raw_word(archive, region, 0x140)
        width = raw_word(archive, index, 0xe0)
        offset = read(1) % size
        byte = offset if forward else size - width // 8 - offset
        if kind == LOAD:
            value = int.from_bytes(ram_bytes(initial_ram, region, byte, width), 'little')
            caches[index] = value
            offsets[index] = offset
            drivers[index] = value if enabled else None
        elif enabled:
            ram_write(initial_ram, region, byte & 0xffffffff, width, read(2))
            ram_write(initial_ram, region, size if forward else -4, 32, 0)
    result = {}
    for net, indices in buses.items():
        active = [drivers[index] for index in indices if drivers[index] is not None]
        union = 0
        for value in active:
            union |= value
        result[net] = union, bool(active), len(set(active)) > 1, active[-1] if active else 0
    return initial_ram, caches, offsets, result


def verify_cases(archive, order, external, buses, ticks):
    loads = [index for index in order if component(archive.records[index])[0] == LOAD]
    coverage = set()
    with fixture_page(PAGE_SIZE) as state, ram_pages(archive, order) as rams:
        for case in range(16):
            seed = bytearray([0xa5] * PAGE_SIZE)
            put(seed, OBSERVE + 144, 8, 0)
            for net, width in external.items():
                if width == 1:
                    value = case & 1 if net in (2107, 2085, 2101, 1734) else (case >> (net % 3)) & 1
                elif net in (2115, 1144):
                    value = (0xf8000005, 0xffffffff, 0x08000009, 0x80000007)[case // 4]
                elif width == 8:
                    value = 0xf8 + case % 8
                else:
                    value = (0x81234567 + net * (case + 1)) & 0xffffffff
                put(seed, net, width, value)
            inputs = {net: get(seed, net, bits) for net, bits in external.items()}
            initial = {(region, offset): bytes((i + region * 17 + offset + case * 13) % 251
                                               for i in range(PAGE_SIZE))
                       for region, (_, offsets) in rams.items() for offset in offsets}
            target_ram, caches, offsets, outcomes = expected(archive, order, buses, inputs, initial)
            changes_ram = initial != target_ram
            conflict_2154 = outcomes[2154][2]
            coverage.add((conflict_2154, changes_ram))
            first_page = None
            for lane, tick in ticks.items():
                ctypes.memmove(state, bytes(seed), PAGE_SIZE)
                for (region, offset), data in initial.items():
                    ctypes.memmove(rams[region][0] + offset, data, PAGE_SIZE)
                tick()
                page = ctypes.string_at(state, PAGE_SIZE)
                require(first_page is None or first_page == page, f'{lane} case {case}: whole state page differs')
                first_page = page
                for (region, offset), data in target_ram.items():
                    require(ctypes.string_at(rams[region][0] + offset, PAGE_SIZE) == data,
                            f'{lane} case {case}: RAM #{region} page {offset} differs')
                for ordinal, index in enumerate(loads):
                    cache = raw_word(archive, index, 0x70)
                    width = raw_word(archive, index, 0xe0)
                    require(get(page, cache, width) == caches[index] and
                            get(page, OBSERVE + 152 + ordinal * 8, 64) == offsets[index] and
                            get(page, OBSERVE + 304 + ordinal * 8, 64) == offsets[index],
                            f'{lane} case {case}: cache or address replay #{index} differs')
                for ordinal, (net, (value, valid, _, replay)) in enumerate(outcomes.items()):
                    width = next(p.bits for p in archive.ports if p.net == net)
                    require(get(page, OBSERVE + ordinal * 16, 64) == value and
                            get(page, OBSERVE + ordinal * 16 + 8, 64) == valid and
                            get(page, net, width) == replay and get(page, net - 1, 8) == valid,
                            f'{lane} case {case}: bus {net} run or replay differs')
                conflict = any(outcome[2] for outcome in outcomes.values())
                require(get(page, OBSERVE + 144, 8) == conflict and
                        get(page, OBSERVE + 128, 64) == outcomes[2154][0] and
                        get(page, 2189, 32) == outcomes[2154][3],
                        f'{lane} case {case}: halt or downstream reader differs')
                if conflict_2154:
                    require(get(page, OBSERVE + 224 + 6 * 8, 64) == 142,
                            f'{lane} case {case}: archived refresh omitted wire conflict evidence')
    require(coverage == {(False, False), (False, True), (True, False), (True, True)},
            'fixture did not independently exercise forbidden and enabled writes on conflict and normal ticks')
    print(f'PASS {len(ticks)} lanes x 16 ticks, {len(loads)} caches and {len(buses)} buses', flush=True)


def execute(args):
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    cli = args.cli.resolve()
    for tool, digest in ((cli, CLI_SHA256), (cli.with_name('LLVM-C.dll'), LLVM_SHA256)):
        require(sha(tool.read_bytes()) == digest, f'{tool}: unexpected compiler digest')
    archive = export_run_archive(args.request, board='rv32im', request_index=2)
    observed = observed_order(archive, LEGACY_FAMILIES)
    run = reference_body(archive, observed)
    refresh = refresh_blocks(archive)
    port_service = PortBindings(args.request, board='rv32im', request_index=2)
    mixed = port_service.net(2154, identity=RequestIdentity.from_archive(archive))
    require([d.port.record_index for d in mixed.drivers] == [54, 56, 55, 28, 3]
            and mixed.settlement.owner.record_index == 3, '2154 order or settlement evidence differs')
    cohort = set(CORE)
    if args.selection == 'family':
        cohort.update(i for i, raw in enumerate(archive.records) if component(raw)[0] in (LOAD, STORE, RAM))
        require(len(cohort) == 21, 'unexpected number of RAM records or supporting actions')
    order = [row.index for row in observed if row.index in cohort and row.phase == 'early']
    require(set(order) == cohort, 'missing early action')
    external, buses = inputs_and_buses(archive, order)
    audit_archive(archive, order, buses, run, refresh)
    driver = work / 'run_ram_family_test.exe'
    subprocess.run(['g++', *FLAGS, 'native/si/run_plan.cc', 'native/si/run_templates.cc',
                    'native/si/run_ram_family_test.cc', '-o', driver],
                   check=True, timeout=75)
    packet = work / 'ram.prepared'
    packet.write_text(prepared(replace(archive, source=b''), order, external, buses), encoding='ascii')
    for mutation, diagnostic in {
            'wrong_request': 'identity mismatch', 'missing_bus': 'unbound RAM load bus',
            'wrong_order': 'shared bus contributor order mismatch',
            'missing_cache': 'missing or reused RAM load cache',
            'projected_real_load': 'projected guarded drive record identity mismatch',
            'delay_uses_ram_cache': 'unknown or reused state pair slot',
            'wrong_region': 'RAM link disagrees', 'unknown_option_pin': 'unverified RAM option pin',
            'stale_region': 'RAM load version', 'unguarded_commit': 'requires a guarded',
            'missing_replay_effect': 'requires its offset replay first',
            'missing_cache_effect': 'has no replay cache write',
            'missing_replay': 'plan changes original steps', 'missing_commit': 'plan changes original steps',
    }.items():
        result = subprocess.run([driver, packet, mutation], capture_output=True, text=True, timeout=5)
        require(result.returncode == 1 and not result.stdout and diagnostic in result.stderr,
                f'negative {mutation}: stdout={result.stdout}, stderr={result.stderr}')
        print(f'PASS rejected {mutation}', flush=True)
    candidate = subprocess.check_output([driver, packet], text=True, timeout=5).splitlines()
    reference = [line for index in order for line in run[index]]
    for ordinal, net in enumerate(buses):
        reference.extend((f'store(#RUN_OBSERVE + {ordinal * 16}, U64 vid{net})',
                          f'store(#RUN_OBSERVE + {ordinal * 16 + 8}, U64 zid{net})'))
    reference.append('store(#RUN_OBSERVE + 128, U64 vid2189)')
    ticks = {}
    for lane, region in (('reference', reference), ('candidate', candidate)):
        source = fixture_source(archive, order, external, buses, region, refresh)
        ticks[lane] = fixture_tick(compile_fixture(work, cli, lane, source))
    verify_cases(archive, order, external, buses, ticks)
    print(f'PASS {args.selection} records {order}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--request', type=Path, required=True)
    parser.add_argument('--cli', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--selection', choices=('core', 'family'), required=True)
    try:
        execute(parser.parse_args())
    except (Rejected, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, f'FAIL RAM family: {error}\n')


if __name__ == '__main__':
    main()
