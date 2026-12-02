#!python3
"""Verify the optional bus pass in fixed-O2 artifacts and an offline host."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / 'simplexc/sema/testdata/exclusive_buses.si'
HOST = ROOT / 'simplexc/tools/exclusive_buses_host.cc'

MUTANTS = {
    'overlap': ('if selector == (U2 2) {', 'if selector != (U2 0) {'),
    'guard-version': ('// guard-version', 'selector = U2 2'),
    'aliased-guard': ('// guard-version', 'force_second(selector)'),
    'unknown-write': (
        '// unknown-write', 'if selector == (U2 3) { value |= U16 0x8000 }',
    ),
    'unknown-reader': ('// unknown-reader', 'store(#BASE + 40, intersection)'),
}


def run(command, log_path):
    with log_path.open('w', encoding='utf-8') as log:
        result = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT,
                                cwd=ROOT, check=False, timeout=60)
    if result.returncode:
        raise ValueError(f'{command[0]} failed, see {log_path}')


def check(cli, work):
    work.mkdir()
    fixture = FIXTURE.read_text(encoding='ascii')
    cases = {'exclusive': fixture}
    for name, (anchor, mutation) in MUTANTS.items():
        if fixture.count(anchor) != 1:
            raise ValueError(f'{name}: fixture anchor must occur exactly once')
        cases[name] = fixture.replace(anchor, mutation)

    for name, text in cases.items():
        source = work / f'{name}.si'
        source.write_text(text, encoding='ascii')
        for enabled in (False, True):
            arm = work / f'{name}.{"enabled" if enabled else "default"}'
            log = arm.with_suffix(arm.suffix + '.compile.log')
            blob = f'{arm}.bin'
            obj = f'{arm}.obj'
            program = f'{arm}.exe'
            options = ['--exclusive-buses'] if enabled else []
            run([cli, '--src', source, '--out', blob, '--obj-out', obj,
                 '--ir-out', f'{arm}.ll', *options], log)
            messages = log.read_text(encoding='utf-8').splitlines()
            expected = f'[exclusive-buses] simplified={int(name == "exclusive")}'
            if enabled and expected not in messages:
                raise ValueError(f'{name}: expected {expected} in {log}')
            if not enabled and any('[exclusive-buses]' in m for m in messages):
                raise ValueError(f'{name}: bus pass ran by default')
            run(['g++', '-std=c++23', '-O2', '-Wall', '-Wextra', '-Wpedantic',
                 '-Werror', HOST, obj, '-o', program], Path(f'{arm}.link.log'))
            run([program, name], Path(f'{arm}.trace'))

        def same(suffix):
            a = work / f'{name}.default.{suffix}'
            b = work / f'{name}.enabled.{suffix}'
            return a.read_bytes() == b.read_bytes()

        if name == 'exclusive' and same('bin'):
            raise ValueError('exclusive: the two O2 blobs must differ')
        if name != 'exclusive':
            for suffix in ('ll', 'bin', 'bin.entry', 'bin.stubs'):
                if not same(suffix):
                    raise ValueError(f'{name}: fallback {suffix} differs')
        if not same('trace'):
            raise ValueError(f'{name}: host results differ')
        print((work / f'{name}.enabled.trace').read_text(encoding='ascii').strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('cli', type=Path)
    parser.add_argument('work', type=Path, help='new output directory')
    args = parser.parse_args()
    try:
        check(args.cli.resolve(), args.work.resolve())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f'FAIL {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
