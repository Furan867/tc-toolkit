#!python3
"""Replay the archive and diagnosis ROM with the offline shared-division pilot."""

import argparse
import ctypes
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
STDLIB = ROOT / 'simplexc/corpus/stdlib_prefix.si'
BUILD = ROOT / 'simplexc/build'
ORIGINAL_SHA = '0a386bbc9ee4a43b28e5bcfa48a4c8f715f9628fa47ed61486c82efa3cca082f'
ARMS = ('original', 'demand', 'strict-original', 'strict-demand')


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(command, out, err=None):
    with out.open('w', encoding='utf-8') as log:
        if err is None:
            subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True)
        else:
            with err.open('w', encoding='utf-8') as error:
                subprocess.run(command, stdout=log, stderr=error, check=True)


def source_mutant(source, destination):
    original = source.read_bytes()
    anchor = b'            var vid2419 = U32 quotient_531\n'
    require(original.count(anchor) == 1, 'strict reader anchor differs')
    reader = b'            if vid2419 == (U32 0x12345678) { halt() }\n'
    destination.write_bytes(original.replace(anchor, anchor + reader))
    # Resolve the marked SI lines after splicing, including operand declarations.
    lines = original.splitlines()
    begin = next(i for i, line in enumerate(lines, 1)
                 if b'let divident_532 = (U32 vid1901)' in line)
    end = next(i for i, line in enumerate(lines, 1) if i > begin
               and b'let quotient_531 = divident_531 / divisor_531' in line)
    return begin, end


def compile_arms(asset, work):
    original = asset / 'request/request.si'
    mutant = work / 'strict.si'
    begin, end = source_mutant(original, mutant)
    for arm in ARMS:
        out = work / arm
        source = mutant if arm.startswith('strict') else original
        command = [BUILD / 'simplexc_cli.exe', '--src', source, '--stdlib', STDLIB,
                   '--objs-dir', BUILD / 'objs', '--debug-info', '--obj-out',
                   out.with_suffix('.obj'), '--out', out.with_suffix('.bin'),
                   '--offsets-out', out.with_suffix('.offsets.json')]
        if arm.endswith('demand'):
            command.append('--division-demand')
        run(command, out.with_suffix('.compile.log'))
        run(['objdump', '-dl', '-Mintel', out.with_suffix('.obj')],
            out.with_suffix('.asm'))
        offset = json.loads(out.with_suffix('.offsets.json').read_text(encoding='utf-8'))
        prefix = offset['line_offset']
        save_sites(out, prefix + begin, prefix + end)
    require(sha(work / 'original.bin') == ORIGINAL_SHA, 'original O2 fingerprint differs')
    for suffix in ('.bin', '.bin.entry', '.bin.stubs'):
        require(sha(work / f'strict-original{suffix}') == sha(work / f'strict-demand{suffix}'),
                f'strict fallback must preserve {suffix}')
    chosen = (work / 'demand.compile.log').read_text(encoding='utf-8')
    rejected = (work / 'strict-demand.compile.log').read_text(encoding='utf-8')
    require(chosen.count('gated shared U32 division') == 1, 'expected one adopted pair')
    require('rejected: unconditional reader' in rejected, 'missing strict-read rejection')
    require('gated shared U32 division' not in rejected, 'strict arm adopted a pair')


def save_sites(out, begin, end):
    asm = out.with_suffix('.asm').read_text(encoding='utf-8')
    source_line = 0
    sites = {}
    in_main = False
    for line in asm.splitlines():
        if re.match(r'^[0-9a-f]+ <[^>]+>:$', line):
            in_main = line.endswith(' <tc_main>:')
        if not in_main:
            continue
        location = re.search(r'\.si:(\d+)(?: \(discriminator \d+\))?$', line)
        if location:
            source_line = int(location[1])
        match = re.match(r'^\s*([0-9a-f]+):\s*((?:[0-9a-f]{2} )+)[ \t]+div\s+', line)
        if match and begin <= source_line <= end:
            sites[int(match[1], 16)] = match[2].strip()
    require(len(sites) == 1, f'{out.name}: expected exactly one target machine div: {sites}')
    out.with_suffix('.sites.json').write_text(json.dumps(sites) + '\n', encoding='ascii')


def install_breakpoints(path, sim, blob):
    sites = json.loads(Path(os.environ['TC_DIVISION_PILOT_SITES']).read_text(encoding='ascii'))
    commands = []
    for site, raw in sites.items():
        offset = int(site)
        address = sim.code_alloc + offset
        opcode = bytes.fromhex(raw)
        require(blob[8 + offset:8 + offset + len(opcode)] == opcode, 'COFF vs blob mismatch')
        require(ctypes.string_at(address, len(opcode)) == opcode, 'blob vs host text mismatch')
        commands.extend((f'break *{address:#x}', 'commands', 'silent',
                         f'printf "DIV_SITE {offset:#x}\\n"', 'continue', 'end'))
    path.write_text('\n'.join(commands) + '\n', encoding='ascii')
    ctypes.WinDLL('kernel32').DebugBreak()


def guest_cycles(thread):
    query = ctypes.WinDLL('kernel32', use_last_error=True).QueryThreadCycleTime
    query.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint64)]
    query.restype = ctypes.c_int
    count = ctypes.c_uint64()
    if not query(thread, ctypes.byref(count)):
        raise ctypes.WinError(ctypes.get_last_error())
    return count.value


def replay_child(prior, flags):
    sys.path.insert(0, str(prior))
    probe = importlib.import_module('probe')
    machine = importlib.import_module('machine_sites')
    machine.debugger_sites = install_breakpoints
    run_to = probe.run_to

    def measured(sim, host, target):
        begin = guest_cycles(sim.thread)
        t0 = time.perf_counter_ns()
        run_to(sim, host, target)
        wall = time.perf_counter_ns() - t0
        cycles = guest_cycles(sim.thread) - begin
        print(json.dumps({'phase': 'timing', 'wall_ns': wall, 'thread_cycles': cycles}))

    probe.run_to = measured
    sys.argv = [str(prior / 'probe.py'), *flags]
    return probe.main()


def replay(prior, asset, work, arm, target, label, fixture=False, debug=False):
    out = work / label
    blob = work / f'{arm}.bin'
    command = [sys.executable, '-B', Path(__file__).resolve(), '_replay', prior,
               asset, 'run', blob, str(target)]
    if fixture:
        command.append('--fixture')
    if debug:
        script = out.with_suffix('.gdb')
        os.environ['TC_DIVISION_PILOT_SITES'] = str(work / f'{arm}.sites.json')
        command += ['--debugger-sites', script]
        command = ['gdb', '-q', '-batch', '-ex', 'set confirm off',
                   '-ex', 'set auto-solib-add off', '-ex', 'run',
                   '-ex', f'source {script.as_posix()}', '-ex', 'continue',
                   '--args', *command]
        path = out.with_suffix('.debug.log')
        run(command, path)
    else:
        path = out.with_suffix('.jsonl')
        run(command, path, out.with_suffix('.host.log'))
    log = path.read_text(encoding='utf-8')
    rows = [json.loads(line) for line in log.splitlines() if line.startswith('{')]
    require(any(r['phase'] == 'close' and r['result'] == 'exited_clean' for r in rows), path)
    require(any(r['phase'] == 'commit' and r['target'] == target for r in rows), path)
    if debug:
        require('exited normally' in log and 'Breakpoint ' in log, path)
    count = sum(line.startswith('DIV_SITE ') for line in log.splitlines())
    return rows, count


def visible(rows):
    return [{k: v for k, v in row.items() if k != 'elapsed_s'}
            for row in rows if row['phase'] in ('ram', 'commit', 'outputs')]


def machine_checks(prior, asset, work):
    sys.path.insert(0, str(prior))
    machine = importlib.import_module('machine_sites')
    print(machine.verify_original_div_per_commit(work / 'original.asm'), flush=True)
    archive, _ = replay(prior, asset, work, 'original', 262143, 'original-archive')
    demand, hits = replay(prior, asset, work, 'demand', 262143, 'demand-archive', debug=True)
    require(hits == 0 and visible(archive) == visible(demand), 'archive O2/state mismatch')
    print('archive: target div 262144 -> 0, same RAM, commit, registers and mapped state', flush=True)
    fixtures = {}
    for arm, expected in zip(ARMS, (18, 11, 18, 18)):
        rows, count = replay(prior, asset, work, arm, 17, f'{arm}-fixture',
                             fixture=True, debug=True)
        require(count == expected, f'{arm}: target div count {count} vs {expected}')
        fixtures[arm] = visible(rows)
        print(f'fixture {arm}: target div {count}, register oracle passed', flush=True)
    for left, right in (('original', 'demand'), ('strict-original', 'strict-demand')):
        require(fixtures[left] == fixtures[right], f'{left}/{right}: final state differs')
    print('fixture: each on/off pair has identical RAM, commit, registers and mapped state',
          flush=True)
    return visible(archive), fixtures['original']


def timing_pairs(prior, asset, work, pairs, target, fixture, expected_state):
    kind = 'fixture' if fixture else 'archive'
    samples = []
    for index in range(pairs):
        trial = {}
        order = ('original', 'demand') if index % 2 == 0 else ('demand', 'original')
        for arm in order:
            rows, _ = replay(prior, asset, work, arm, target,
                             f'{kind}-time-{index:02d}-{arm}', fixture=fixture)
            require(visible(rows) == expected_state, f'{kind} {index} {arm}: state differs')
            trial[arm] = next(row for row in rows if row['phase'] == 'timing')
        samples.append(trial)
    for key in ('wall_ns', 'thread_cycles'):
        baseline = [p['original'][key] for p in samples]
        demand = [p['demand'][key] for p in samples]
        delta = [100 * (b / a - 1) for a, b in zip(baseline, demand) if a]
        print(f'{kind} {key} {pairs} pairs: original median {statistics.median(baseline):g}, '
              f'demand median {statistics.median(demand):g}, '
              f'paired delta median {statistics.median(delta):+.2f}% '
              f'(range {min(delta):+.2f}% to {max(delta):+.2f}%)', flush=True)


def main():
    if len(sys.argv) > 2 and sys.argv[1] == '_replay':
        return replay_child(Path(sys.argv[2]), sys.argv[3:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--asset', required=True, type=Path)
    parser.add_argument('--pure-reuse', required=True, type=Path)
    parser.add_argument('--work', type=Path, default=Path('tmp/shared-run/pilot'))
    parser.add_argument('--pairs', type=int, default=12)
    args = parser.parse_args()
    os.environ['PYTHONPATH'] = os.pathsep.join((str(ROOT), str(ROOT / 'simplexc/tools')))
    os.environ['PYTHONUTF8'] = '1'
    sys.path.insert(0, str(ROOT))
    sys.path.insert(0, str(ROOT / 'simplexc/tools'))
    try:
        require(args.pairs > 0, 'pairs must be positive')
        asset, prior, work = (p.resolve() for p in (args.asset, args.pure_reuse, args.work))
        work.mkdir(parents=True, exist_ok=True)
        for path in (asset / 'request/request.si', BUILD / 'LLVM-C.dll', STDLIB,
                     BUILD / 'objs/entry_shim.o', BUILD / 'objs/rt_min.o'):
            print(f'{sha(path)} {path}', flush=True)
        compile_arms(asset, work)
        archive, fixture = machine_checks(prior, asset, work)
        timing_pairs(prior, asset, work, args.pairs, 262143, False, archive)
        timing_pairs(prior, asset, work, args.pairs, 17, True, fixture)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
