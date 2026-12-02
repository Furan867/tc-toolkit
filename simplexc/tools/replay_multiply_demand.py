#!python3
"""Replay multiply-demand on the fixed SI archive and offline ROM fixtures."""

import argparse
import ctypes
import importlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

from check_division_demand import (
    BUILD, ROOT, STDLIB, require, run, sha, visible,
)
from check_multiply_demand import ADOPTED, check_shapes


SOURCE_SHA = (
    '959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950'
)
BASELINE_SHA = (
    '0a386bbc9ee4a43b28e5bcfa48a4c8f715f9628fa47ed61486c82efa3cca082f'
)
ALU_SOURCE_SHA = (
    '485b7aaa833a50e05c1c4c36b09e224e089c4445070a8892591688bfc0d086b9'
)
ALU_BASELINE_SHA = (
    '1c2d4d29f15102bfd79d45cf2de7690598e108cfa381b4325d3b41cc3df5e743'
)


def compile_arm(source, stem, enabled, debug=True):
    command = [BUILD / 'simplexc_cli.exe', '--src', source,
               '--stdlib', STDLIB, '--objs-dir', BUILD / 'objs',
               '--out', stem.with_suffix('.bin')]
    if enabled:
        command.append('--multiply-demand')
    obj = stem.with_suffix('.obj')
    if debug:
        command += ['--debug-info', '--obj-out', obj,
                    '--offsets-out', stem.with_suffix('.offsets.json')]
    log = stem.with_suffix('.compile.log')
    run(command, log)
    if debug:
        run(['objdump', '-dl', '-Mintel', obj], stem.with_suffix('.asm'))
    return log.read_text(encoding='utf-8')


def check_same_blob(first, second):
    for suffix in ('.bin', '.bin.entry', '.bin.stubs'):
        require(sha(first.with_suffix(suffix)) ==
                sha(second.with_suffix(suffix)),
                f'{first.name}/{second.name}: different {suffix}')


def strict_source(source, destination, multiply_line):
    lines = source.read_bytes().splitlines(keepends=True)
    product = lines[multiply_line - 1]
    decl = re.match(rb'(\s*)(?:var|let) (\w+) = .*\*', product)
    require(decl is not None, 'adopted location is not a product declaration')
    indent, name = decl.groups()
    newline = b'\r\n' if product.endswith(b'\r\n') else b'\n'
    lines.insert(multiply_line, indent + b'if ' + name +
                 b' == (U64 0x1d415e7a9301b2af) { halt() }' + newline)
    destination.write_bytes(b''.join(lines))


def find_site(stem, source, line):
    layout_file = stem.with_suffix('.offsets.json')
    layout = json.loads(layout_file.read_text(encoding='utf-8'))
    section, = [record for record in layout['sections']
                if record['obj'] == 0 and record['name'] == '.text']
    asm = stem.with_suffix('.asm').read_text(encoding='utf-8')
    location = re.compile(re.escape(source.name) +
                          r':(\d+)(?: \(discriminator \d+\))?$')
    instruction = re.compile(r'^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2} )+)'
                             r'\s+i?mul\s+')
    current = 0
    sites = []
    for text in asm.splitlines():
        match = location.search(text)
        if match:
            current = int(match[1])
        match = instruction.match(text)
        if match and current == line:
            offset = section['blob_off'] + int(match[1], 16)
            sites.append((offset, match[2].strip()))
    require(len(sites) == 1,
            f'{stem.name}: expected one product site, {sites}')
    offset, opcode = sites[0]
    payload = stem.with_suffix('.bin').read_bytes()
    start = layout['header_len'] + offset
    code = bytes.fromhex(opcode)
    require(payload[start:start + len(code)] == code,
            f'{stem.name}: object/assembled bytes differ')
    info = {
        'offset': offset, 'opcode': opcode, 'header_len': layout['header_len'],
        'source_line': line - layout['line_offset'],
    }
    site_file = stem.with_suffix('.site.json')
    site_file.write_text(json.dumps(info) + '\n', encoding='ascii')
    print(f'{stem.name}: assembled multiply {offset:#x} ({opcode})',
          flush=True)
    return info


def build_arms(source, work, baseline_sha, strict):
    off, on = work / 'off', work / 'on'
    compile_arm(source, off, False)
    require(sha(off.with_suffix('.bin')) == baseline_sha,
            'original O2 blob differs')
    report = compile_arm(source, on, True)
    found = re.findall(rf'^\[multiply-demand\] (\d+) {ADOPTED}$', report, re.M)
    require(len(found) == 1, f'expected one adopted product: {report}')
    line = int(found[0])
    arms = {off: find_site(off, source, line), on: find_site(on, source, line)}
    if strict:
        mutant = work / 'strict.si'
        strict_source(source, mutant, arms[on]['source_line'])
        strict_off, strict_on = work / 'strict-off', work / 'strict-on'
        compile_arm(mutant, strict_off, False)
        rejected = compile_arm(mutant, strict_on, True)
        require(ADOPTED not in rejected and
                'rejected: unconditional reader' in rejected,
                f'strict-read witness: {rejected}')
        check_same_blob(strict_off, strict_on)
        for arm in (strict_off, strict_on):
            arms[arm] = find_site(arm, mutant, line)
    for arm in (off, on):
        plain = work / f'{arm.name}-no-debug'
        compile_arm(source, plain, arm == on, debug=False)
        check_same_blob(arm, plain)
    return arms


def install_sites(script, sim, blob, info, tick=None):
    offset = info['offset']
    address = sim.code_alloc + offset
    opcode = bytes.fromhex(info['opcode'])
    start = info['header_len'] + offset
    require(blob[start:start + len(opcode)] == opcode,
            'blob site bytes differ')
    require(ctypes.string_at(address, len(opcode)) == opcode,
            'host site bytes differ')
    hit = ('printf "MUL_SITE\\n"' if tick is None else
           f'printf "MUL_SITE %d\\n", *(int *){ctypes.addressof(tick):#x}')
    commands = (f'break *{address:#x}', 'commands', 'silent', hit,
                'continue', 'end')
    script.write_text('\n'.join(commands) + '\n', encoding='ascii')


def run_child(kind, prior, script, site, flags):
    sys.path.insert(0, str(prior))
    if kind == 'alu':
        from check_rv32im_archive import REGISTER_ID

        probe = importlib.import_module('host_probe')
        info = json.loads(site.read_text(encoding='ascii'))
        close = probe.support.Host.close

        def breakpoint(sim, blob, tick, _inline):
            install_sites(script, sim, blob, info, tick)

        def record_registers(sim):
            address = sim.spec.addr(f'DATA_{REGISTER_ID}')
            regs = struct.unpack('<32I', ctypes.string_at(address, 128))[::-1]
            print('ALU_ROM_REGISTERS ' + json.dumps(regs), flush=True)
            return close(sim)

        probe.breakpoint_file = breakpoint
        probe.support.Host.close = record_registers
        # RV32M words with funct3 0..3 are MUL, MULH, MULHSU and MULHU.
        words = struct.iter_unpack('<I', probe.rom())
        mul_ticks = [tick for tick, (word,) in enumerate(words)
                     if word & 0xfe00407f == 0x02000033]
        print('ALU_ROM_MUL_TICKS ' + json.dumps(mul_ticks), flush=True)
    else:
        probe = importlib.import_module('probe')
        if script:
            info = json.loads(site.read_text(encoding='ascii'))
            machine = importlib.import_module('machine_sites')

            def debugger_sites(path, sim, blob):
                install_sites(path, sim, blob, info)
                ctypes.WinDLL('kernel32').DebugBreak()

            machine.debugger_sites = debugger_sites
    sys.argv = [sys.argv[0], *flags]
    return probe.main() or 0


def replay(stem, prior, label, flags, kind='rv32im', debug=False):
    script = stem.parent / f'{stem.name}-{label}.gdb'
    log = stem.parent / f'{stem.name}-{label}.log'
    command = [sys.executable, '-B', Path(__file__).resolve(), '_replay', kind,
               prior, script if debug else '-', stem.with_suffix('.site.json'),
               *flags]
    if debug:
        if script.exists():
            script.unlink()
        if kind == 'alu':
            command.append('--trace')
        else:
            command += ['--debugger-sites', script]
        command = ['gdb', '-nx', '-q', '-batch', '-ex', 'set confirm off',
                   '-ex', 'set auto-solib-add off', '-ex', 'run',
                   '-ex', f'source {script.as_posix()}', '-ex', 'continue',
                   '--args', *command]
    run(command, log)
    lines = log.read_text(encoding='utf-8').splitlines()
    if debug:
        require(script.is_file() and any('exited normally' in row
                                         for row in lines),
                f'{log}: debugger did not complete')
    if kind == 'alu':
        require(any(row.startswith('HOST PASS: 24 ticks') for row in lines),
                f'{log}: diagnostic oracle failed')
        def logged(prefix):
            value, = [json.loads(row.removeprefix(prefix)) for row in lines
                      if row.startswith(prefix)]
            return value

        hits = [int(row.split()[1]) for row in lines
                if row.startswith('MUL_SITE ')]
        state = (logged('ALU_ROM_MUL_TICKS '), hits,
                 logged('ALU_ROM_REGISTERS '))
        return state, len(hits)
    count = sum(row == 'MUL_SITE' for row in lines)
    rows = [json.loads(row) for row in lines if row.startswith('{')]
    require({'phase': 'close', 'result': 'exited_clean'} in rows,
            f'{log}: host exit')
    target = int(flags[-2] if flags[-1] == '--fixture' else flags[-1])
    require(any(row['phase'] == 'commit' and row['target'] == target
                for row in rows), f'{log}: commit missing')
    return visible(rows), count


def check_rv32im(asset, prior, work):
    source = asset / 'request/request.si'
    require(sha(source) == SOURCE_SHA, 'unexpected archive SI')
    arms = build_arms(source, work, BASELINE_SHA, strict=True)
    counts = {}
    for stem in arms:
        flags = [asset, 'run', stem.with_suffix('.bin')]
        fixture, fixture_count = replay(
            stem, prior, 'diagnostic', [*flags, '17', '--fixture'], debug=True)
        counts[stem.name] = (fixture, fixture_count)
        print(f'{stem.name}: diagnostic product count {fixture_count}',
              flush=True)
    for stem in list(arms)[:2]:
        flags = [asset, 'run', stem.with_suffix('.bin')]
        sample, sample_count = replay(
            stem, prior, 'ram-count', [*flags, '23'], debug=True)
        archive, _ = replay(stem, prior, 'ram-full', [*flags, '262143'])
        counts[stem.name] += (sample, sample_count, archive)
        print(f'{stem.name}: archive sample product count {sample_count}',
              flush=True)
    off, on = counts['off'], counts['on']
    require(off[0] == on[0] and off[2] == on[2] and off[4] == on[4],
            'original/candidate state differs')
    require((off[1], on[1]) == (18, 0),
            'division diagnostic product counts differ')
    require((off[3], on[3]) == (24, 0),
            'archive sample multiply counts differ')
    strict_off, strict_on = counts['strict-off'], counts['strict-on']
    require(strict_off == strict_on and strict_off[1] == 18,
            'strict reader fallback did not preserve execution')
    print('PASS: RAM 262144 ticks and 18-tick ROM with matching state',
          flush=True)


def check_alu(source, prior, work):
    require(sha(source) == ALU_SOURCE_SHA, 'unexpected ALU SI')
    arms = build_arms(source, work, ALU_BASELINE_SHA, strict=False)
    registers = []
    for stem in arms:
        state, count = replay(stem, prior, 'diagnostic',
                              [stem.with_suffix('.bin')], kind='alu',
                              debug=True)
        ticks, hits, regs = state
        expected = list(range(24)) if stem.name == 'off' else ticks
        require(0 < len(ticks) < 24 and hits == expected,
                f'{stem.name}: ALU multiply ticks {hits} vs {expected}')
        registers.append(regs)
        print(f'{stem.name}: ALU product count {count}, ticks {hits}',
              flush=True)
    require(len(registers[0]) == 32 and registers[0] == registers[1],
            'ALU diagnostic registers differ')
    print('PASS: all 32 ALU diagnostic registers match', flush=True)


def main():
    if len(sys.argv) > 1 and sys.argv[1] == '_replay':
        kind, prior, script, site = sys.argv[2:6]
        script_path = Path(script) if script != '-' else None
        return run_child(kind, Path(prior), script_path, Path(site),
                         sys.argv[6:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--asset', type=Path, required=True)
    parser.add_argument('--pure-reuse', type=Path, required=True)
    parser.add_argument('--alu-source', type=Path)
    parser.add_argument('--alu-probe-dir', type=Path)
    args = parser.parse_args()
    try:
        require(bool(args.alu_source) == bool(args.alu_probe_dir),
                'ALU source and probe directory are required together')
        tools = ROOT / 'simplexc/tools'
        os.environ['PYTHONPATH'] = os.pathsep.join((str(ROOT), str(tools)))
        os.environ['PYTHONUTF8'] = '1'
        asset = args.asset.resolve()
        work = args.work.resolve()
        names = ('shapes', 'rv32im', 'alu') if args.alu_source else (
            'shapes', 'rv32im')
        for name in names:
            (work / name).mkdir(parents=True, exist_ok=True)
        check_shapes(work / 'shapes')
        check_rv32im(asset, args.pure_reuse.resolve(), work / 'rv32im')
        if args.alu_source:
            os.environ['TC_GAME_DIR'] = str(asset / 'game')
            check_alu(args.alu_source.resolve(), args.alu_probe_dir.resolve(),
                      work / 'alu')
    except (OSError, ValueError, RuntimeError,
            subprocess.SubprocessError) as exc:
        print(f'FAIL {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
