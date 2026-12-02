#!python3
"""Run the pinned private rand-1 board through the resident SDK launcher."""

import argparse
from contextlib import contextmanager
from datetime import datetime, timezone
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace

from evidence import (check_board, check_state, digest, inspect_first_visit,
                      inspect_visit, load, load_fixture, load_oracle, require, score)
from phase import PHASE_FIELDS, check_phase_state, phase_report, read_layout
from phase_save import check_open_save

OBSERVER = 'test.noncpu-rand-observer'
RESIDENT = 'test.resident-board-control'
ENTER_BOARD = 'dev.enter-board'
SCOPE = 'rand-1-no-key'


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def load_resident(path, repo):
    sys.path.insert(0, str(repo))
    spec = importlib.util.spec_from_file_location('resident_playtest', path)
    require(spec is not None and spec.loader is not None, 'cannot load resident playtest')
    resident = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(resident)
    return resident


def verify_grant(grant, output, seconds):
    require(grant['scope'] == SCOPE and isinstance(grant['owner'], str) and grant['owner'],
            'invalid or missing named rand-1 control grant')
    require(Path(grant['output']).resolve() == output, 'grant covers a different output path')
    expires = datetime.fromisoformat(grant['expires_utc'])
    require(expires.tzinfo is not None and
            (expires - datetime.now(timezone.utc)).total_seconds() >= seconds,
            'grant expires before the scheduled run can finish')


@contextmanager
def controller_lock():
    lock = Path(tempfile.gettempdir()) / 'tc-aa-e153ded0/controller.lock'
    stream = lock.open('x', encoding='ascii')
    try:
        with stream:
            stream.write(f'{SCOPE} {os.getpid()}\n')
        yield
    finally:
        lock.unlink()


def require_game_stopped(resident):
    result = subprocess.run(
        ['tasklist.exe', '/FI', f'IMAGENAME eq {resident.GAME_EXE}', '/FO', 'CSV', '/NH'],
        capture_output=True, check=True, timeout=10)
    require(resident.GAME_EXE.lower().encode('ascii') not in result.stdout.lower(),
            'a Turing Complete process is already running')


def stage_game(args, resident, stage):
    case = load(args.fixture / 'case.json')
    seeded = SimpleNamespace(game=args.game, recorder=args.recorder, loader=args.loader,
                             driver=args.driver, enter_board=args.enter_board,
                             board=args.control_board, source=args.fixture / 'host-protocol.si')
    game, board = resident.prepare(seeded, stage)
    shutil.copyfile(args.fixture / case['board'], board)
    for relative, item in case['assets'].items():
        target = stage / resident.PROFILE / 'schematics' / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(args.fixture / item['file'], target)
        require(digest(target) == item['sha256'], f'wrong staged asset: {relative}')
    resident.package(game, OBSERVER, args.observer, ['log', 'services', 'symbol', 'symbol_alias'])
    subprocess.run([args.loader / 'tcmod-cli.exe', game, 'apply', RESIDENT, ENTER_BOARD, OBSERVER],
                   check=True, timeout=20)
    require(digest(board) == case['board_sha256'], 'wrong staged rand-1 board')
    return game, board, case['board_sha256']


def wait_file(resident, process, observation, name, timeout):
    path = observation / name
    error = observation / 'observation-error.txt'
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        require(resident.win32event.WaitForSingleObject(process, 0) !=
                resident.win32event.WAIT_OBJECT_0, 'private game process exited')
        if error.is_file():
            raise ValueError(error.read_text(encoding='utf-8').strip())
        if path.is_file():
            return path
        time.sleep(0.05)
    raise ValueError(f'timed out waiting for {path}')


def play(args, resident, stage, game, board, expected_board, fixture):
    out = args.output
    capture = out / 'capture'
    capture.mkdir()
    log = game / 'tc-modloader-data/loader.log'
    env = {key: value for key, value in os.environ.items() if not key.startswith('TC_')}
    env.update(USERPROFILE=str(stage / 'home'), APPDATA=str(stage / 'home/AppData/Roaming'),
               LOCALAPPDATA=str(stage / 'home/AppData/Local'), TC_BENCH_EVIDENCE=str(capture),
               TC_NONCPU_EVIDENCE=str(out), TC_ENTER_BOARD_LOG='1')
    components, _, expected = fixture
    staged = out / 'circuit.staged.data'
    shutil.copyfile(board, staged)
    require(digest(staged) == expected_board, 'staged board digest differs')
    require_game_stopped(resident)
    with resident.private_process(game, env) as (process, pid):
        print(f'Private PID {pid}', flush=True)
        try:
            profile = stage / resident.PROFILE
            resident.await_result(process, log, lambda text: True if
                                  f'Save isolation applied: {profile}' in text else None)
            before, first = resident.paired_visit(process, pid, log, capture, 1, 'sandbox', ((), ()))
            write_json(out / 'visits.json', [first])
            visit = inspect_first_visit(out, components)
            opened = out / 'circuit.after-open.data'
            shutil.copyfile(board, opened)
            source = capture / first['source']
            save = check_open_save(staged, opened, source)
            write_json(out / 'first-open-save.json', save)
            (out / 'bind').touch(exist_ok=False)
            board_info = load(wait_file(resident, process, out, 'board.json', 8))
            generation = check_board(board_info, components, pid)
            if args.phase_check:
                state_bytes, slots = read_layout(source)
                require(digest(source) == visit['source'] and resident.snapshot(capture) == before,
                        'same-request source or capture changed before diagnostics')
                for channel in board_info['channels']:
                    require(channel['offset'] == slots[channel['name']],
                            f'SDK wire offset differs from SI: {channel["name"]}')
                write_json(out / 'phase-layout.json', {
                    'source_sha256': visit['source'], 'pid': pid, 'generation': generation,
                    'state_bytes': state_bytes, 'slots': slots,
                })
                layout = (pid, generation, state_bytes, *(slots[name] for name in PHASE_FIELDS))
                part = out / 'phase-slots.part'
                part.write_text(' '.join(map(str, layout)) + '\n', encoding='ascii')
                part.rename(out / 'phase-slots')
            if args.long_proof:
                (out / 'prove-long').touch(exist_ok=False)
            (out / 'prove').touch(exist_ok=False)
            proof = load(wait_file(resident, process, out, 'state.json',
                                   args.long_timeout if args.long_proof else 12))
            if args.phase_check:
                require(resident.snapshot(capture) == before and digest(source) == visit['source'],
                        'same-request source or capture changed during diagnostics')
                report = phase_report(load(out / 'phase.json'), expected, pid, generation)
                write_json(out / 'phase-oracle.json', report)
                check_phase_state(report, proof, pid, generation)
            else:
                check_state(proof, expected, pid, generation)
            require(digest(board) == save['after_open_sha256'],
                    'private board changed after first open')
            if args.measure:
                if args.uncapped:
                    (out / 'measure-uncapped').touch(exist_ok=False)
                (out / 'measure').touch(exist_ok=False)
                wait_file(resident, process, out, 'samples.json', 52)
            require(resident.snapshot(capture) == before, 'compile or JIT changed during the run')
            require(digest(board) == save['after_open_sha256'],
                    'private board changed after first open')
            if args.phase_check:
                result = dict(visit, generation=generation, semantic_targets=list(range(4)),
                              semantic_source='SI-validated Delay commit and caches plus refreshed wires')
                if args.measure:
                    result['readings'] = score(load(out / 'samples.json'), pid, generation,
                                               load_oracle(args.fixture))
            else:
                result = inspect_visit(args.fixture, out)
            write_json(out / 'result.json', result)
        finally:
            shutil.copyfile(board, out / 'circuit.before-exit.data')
            if log.is_file():
                shutil.copyfile(log, out / 'loader.log')
            write_json(out / 'private-inputs.json', {
                'pid': pid, 'board_sha256': digest(board), 'game_exe_sha256':
                digest(game / resident.GAME_EXE), 'resident_sdk': 'fd494ab',
                'recorder_sha256': digest(args.recorder), 'observer_sha256': digest(args.observer),
                'private_profile': str(stage / resident.PROFILE), 'compiler': 'reference',
            })
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    names = ('repo', 'resident', 'fixture', 'game', 'loader', 'recorder', 'driver',
             'enter-board', 'observer', 'control-board', 'output')
    for field in names:
        parser.add_argument('--' + field, type=Path, required=True)
    parser.add_argument('--grant', type=Path)
    parser.add_argument('--stage-only', action='store_true',
                        help='stage and verify ordinary assets, with no game or control lock')
    parser.add_argument('--long-proof', action='store_true', help='include the full-period boundary')
    parser.add_argument('--long-timeout', type=int, default=180)
    parser.add_argument('--measure', action='store_true', help='sample the 45 second fixed window')
    parser.add_argument('--phase-check', action='store_true',
                        help='log same-request Delay slots and explicitly refresh the final short target')
    parser.add_argument('--uncapped', action='store_true',
                        help='request the SDK performance probe clock for this measurement')
    args = parser.parse_args()
    require(not args.uncapped or (args.phase_check and args.measure),
            '--uncapped requires --phase-check and --measure')
    require(not args.phase_check or not args.long_proof,
            '--phase-check only supports the four short proof targets')
    args.output = args.output.resolve()
    resident = load_resident(args.resident, args.repo)
    fixture = load_fixture(args.fixture)
    if args.stage_only:
        args.output.mkdir(parents=True)
        game, board, board_digest = stage_game(args, resident, args.output)
        print(json.dumps({'game': str(game), 'board': str(board), 'sha256': board_digest}))
        return
    require(args.long_timeout > 0, '--long-timeout must be positive')
    require(args.grant is not None, 'a named --grant is required for live operation')
    grant = load(args.grant)
    budget = 45 + (args.long_timeout if args.long_proof else 12) + (52 if args.measure else 0)
    verify_grant(grant, args.output, budget)
    with controller_lock():
        require_game_stopped(resident)
        args.output.mkdir(parents=True)
        write_json(args.output / 'grant.json', grant)
        with tempfile.TemporaryDirectory(prefix='tc-rand-') as temp:
            stage = Path(temp)
            game, board, expected_board = stage_game(args, resident, stage)
            verify_grant(grant, args.output, budget - 15)
            print(json.dumps(play(args, resident, stage, game, board, expected_board, fixture),
                             indent=2, allow_nan=False))


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
        sys.exit(f'rand-1 private run: {error}')
