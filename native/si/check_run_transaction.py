#!python3
"""Verify whole-request selection against the archived Counter and RV32IM requests."""

import argparse
import ctypes
import json
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from check_counter_run_bridge import archive_input, prepare, require
from check_counter_archive import CounterArchive
from check_run_families import LEGACY_FAMILIES, observed_order
from recompile_corpus import compile_one
from services import si_archive
from tools.check_si_emission_order import observe_mode


def compile_reference(source: Path, blob: Path, dll: Path) -> None:
    source_bytes = si_archive.read_file(source, si_archive.FILE_LIMIT)
    dll_sha = si_archive.sha(si_archive.read_file(dll, si_archive.FILE_LIMIT))
    require(dll_sha == si_archive.COMPILER_SHA, 'reference DLL identity mismatch')
    print(f'REFERENCE flags=0 source_sha256={si_archive.sha(source_bytes)} dll_sha256={dll_sha}',
          flush=True)
    with os.add_dll_directory(str(dll.parent)):
        code, entry, length = compile_one(ctypes.CDLL(str(dll)), source_bytes)
    require(len(code) == length, 'reference compile length mismatch')
    blob.write_bytes(code)
    blob.with_suffix('.bin.entry').write_text(f'{entry:x}\n', encoding='ascii')


def rv32_packet(archive: si_archive.RunArchive) -> str:
    actions = observed_order(archive, LEGACY_FAMILIES)
    refresh = observe_mode(archive.source, archive.refresh_span, archive.records)
    require(tuple(action.index for action in actions) == refresh['indices'],
            'RV32IM run and refresh observations disagree')
    records = [si_archive.component(record) for record in archive.records]
    return '\n'.join([
        'prepared_run 1',
        f'identity {archive.exe_sha256} {archive.board} {archive.session_id} '
        f'{archive.pid} {archive.request_index} {archive.source_sha256}',
        'observed_region',
        f'records {len(archive.records)}',
        *(f'{i} {kind} {permanent_id}' for i, (kind, permanent_id) in enumerate(records)),
        f'ports {len(archive.ports)}',
        *(f'{p.record_index} {p.direction} {p.pin} {p.net} {p.bits}' for p in archive.ports),
        'slots 0',
        f'actions {len(actions)}',
        *(f'{action.index} {action.phase}' for action in actions),
        'end',
        '',
    ])


def write_fixture(work: Path, source: bytes, span: tuple[int, int], packet: str) -> None:
    work.mkdir()
    start, stop = span
    require(0 < start < stop < len(source), f'{work.name}: invalid run span')
    (work / 'prepared.txt').write_text(packet, encoding='ascii', newline='\n')
    (work / 'prefix.si').write_bytes(source[:start])
    (work / 'suffix.si').write_bytes(source[stop:])


def run_logged(command: list[Path | str], work: Path, log: str, timeout: int,
               *, env: dict[str, str] | None = None) -> None:
    result = subprocess.run(command, capture_output=True, text=True, encoding='utf-8',
                            errors='replace', timeout=timeout, env=env)
    (work / log).write_text(result.stdout + result.stderr, encoding='utf-8')
    print(result.stdout, end='', flush=True)
    require(result.returncode == 0, f'exit {result.returncode}, see {work / log}')


def check_publications(work: Path, counter: CounterArchive, rv32im: si_archive.RunArchive) -> None:
    evidence = {}
    for trial in ('success', 'coverage', 'compile-failure', 'after-failure-rv32im',
                  'invalid-entry', 'wrong-request', 'after-failure-counter'):
        directory = work / trial
        independent = trial in ('success', 'after-failure-counter')
        board = rv32im if trial in ('coverage', 'after-failure-rv32im') else counter
        source = (directory / 'published.si').read_bytes()
        blob = (directory / 'published.bin').read_bytes()
        entry = int((directory / 'published.bin.entry').read_text(encoding='ascii'), 16)
        arm = 'candidate' if independent else 'original'
        require(source == (directory / f'{arm}.si').read_bytes()
                and blob == (directory / f'{arm}.bin').read_bytes()
                and entry == int((directory / f'{arm}.bin.entry').read_text(encoding='ascii'), 16),
                f'{trial}: source, machine code and entry came from different attempts')
        if independent:
            require(source.startswith(board.source[:board.start])
                    and source.endswith(board.source[board.stop:])
                    and len(source) > board.start + len(board.source) - board.stop
                    and source != board.source,
                    f'{trial}: candidate did not replace exactly the run region')
            require(not (directory / 'original.si').exists(), f'{trial}: original callback ran')
        else:
            require(source == board.source, f'{trial}: original request changed')
            if trial == 'invalid-entry':
                require(blob != (directory / 'candidate.bin').read_bytes(),
                        'invalid candidate artifact was published')
            else:
                require(not (directory / 'candidate.bin').exists(),
                        f'{trial}: unexpected candidate artifact')
        evidence[trial] = {
            'source_sha256': si_archive.sha(source),
            'blob_sha256': si_archive.sha(blob),
            'entry': entry,
        }
    require((work / 'compile-failure' / 'candidate.si').read_bytes()
            == (work / 'success' / 'published.si').read_bytes(),
            'injected failure compiled a different candidate source')
    require(evidence['success'] == evidence['after-failure-counter'],
            'Counter source, artifact or entry changed after the failures')
    for key in ('source_sha256', 'entry'):
        require(evidence['coverage'][key] == evidence['after-failure-rv32im'][key],
                f'RV32IM fallback {key} changed after failed Counter compilation')
    print('PASS full original bytes on fallback and byte-identical Counter rerun')
    evidence_path = work / 'publications.json'
    evidence_path.write_text(json.dumps(evidence, indent=2) + '\n', encoding='utf-8')


def check_transaction(toolkit: Path, work: Path, bridge: Path) -> None:
    feedback = toolkit / 'tmp' / 'si-feedback'
    counter_path = feedback / 'counter-v6-02b' / 'request'
    rv32im_path = feedback / 'rv32im-v6-02' / 'request'
    counter = archive_input(counter_path)
    rv32im = si_archive.export_run_archive(rv32im_path, board='rv32im', request_index=2)
    packet, _ = prepare(counter)
    work.mkdir(parents=True, exist_ok=False)
    write_fixture(work / 'counter', counter.source, (counter.start, counter.stop), packet)
    write_fixture(work / 'rv32im', rv32im.source, rv32im.run_span, rv32_packet(rv32im))
    compiler = toolkit / 'simplexc'
    run_logged([
        bridge, work, counter_path / 'request.si', rv32im_path / 'request.si',
        compiler / 'build' / 'simplexc_cli.exe', compiler / 'corpus' / 'stdlib_prefix.si',
        compiler / 'build' / 'objs', sys.executable, Path(__file__).resolve(),
    ], work, 'transaction.log', 60)
    check_publications(work, counter, rv32im)
    host_env = {**os.environ, 'TC_GAME_DIR': str(counter_path.parent / 'game')}
    run_logged([
        sys.executable, '-B', '-X', 'utf8', compiler / 'tools' / 'check_counter_archive.py',
        '--archive', counter_path, '--work', work / 'counter-o2',
        '--candidate', work / 'success' / 'published.si', '--compiler', 'simplexc',
    ], work, 'counter-o2.log', 90, env=host_env)
    host = work / 'counter-o2'
    published = work / 'success'
    require((host / 'candidate.bin').read_bytes() == (published / 'published.bin').read_bytes()
            and (host / 'candidate.bin.entry').read_bytes()
            == (published / 'candidate.bin.entry').read_bytes()
            and (host / 'candidate.bin.stubs').read_bytes()
            == (published / 'candidate.bin.stubs').read_bytes(),
            'offline host did not use the published Counter code, entry and stub metadata')
    print('PASS published Counter code and entry match the unprobed offline load')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--toolkit', type=Path)
    parser.add_argument('--work', type=Path)
    parser.add_argument('--bridge', type=Path)
    parser.add_argument('--compile-reference', nargs=3, type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        if args.compile_reference:
            compile_reference(*args.compile_reference)
        elif args.toolkit and args.work and args.bridge:
            check_transaction(args.toolkit.resolve(), args.work.resolve(), args.bridge.resolve())
        else:
            parser.error('require --toolkit, --work and --bridge')
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f'FAIL run transaction: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
