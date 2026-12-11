#!python3
"""Verify Sandbox → AND Gate → Sandbox and SDK simulation control on one private PID."""

import argparse
from hashlib import sha256
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

import pywintypes

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from services.bench_evidence import canonical_source
from services import sdk_session as sdk
from services.sdk_session import BOARD, PROFILE, VISIT, digest, snapshot, verify

BOARD_DIGEST = '94e3abd542d212b184f0f4ca94c693ff956669b255b33498555068d0b1c21f6e'
SOURCE_DIGEST = '50ce3bf9ace5dcd227f4cb20f73ee874d1cabad834ddda76d04cd36eeeb821f1'


def prepare(args, stage):
    game = stage / 'game'
    verify(digest(args.board) == BOARD_DIGEST, 'wrong private Sandbox fixture')
    verify(digest(args.source) == SOURCE_DIGEST, 'wrong private Sandbox source fixture')
    sdk.stage_game(args.game, game, loader=args.loader, driver=args.driver,
                   enter_board=args.enter_board, compiler=args.recorder)
    board = stage / PROFILE / BOARD
    board.parent.mkdir(parents=True)
    shutil.copyfile(args.board, board)
    sdk.write_profile_settings(stage / PROFILE)
    return game, board


def paired_visit(process, pid, log, evidence, number, name, before):
    last = None
    settled_at = 0

    def check(text):
        nonlocal last, settled_at
        visits = [row for row in VISIT.findall(text) if int(row[0]) == number]
        if not visits:
            return None
        verify(all(row[1:3] == (name, str(pid)) for row in visits), 'wrong board visit')
        now = snapshot(evidence)
        if (now, len(visits)) != last:
            last = now, len(visits)
            settled_at = time.monotonic()
        if time.monotonic() - settled_at < (1 if number == 1 else 5):
            return None
        return now, len(visits)

    after, level_events = sdk.await_result(process, log, check)
    compiles, jits = (tuple(item for item in current if item not in old)
                     for old, current in zip(before, after, strict=True))
    receipt = {'visit': number, 'board': name, 'pid': pid, 'level_events': level_events,
               'fresh_compiles': [path.name for path in compiles],
               'fresh_jits': [path.name for path in jits]}
    if not jits:
        return after, receipt | {'status': 'no-jit-load-observed'}
    return after, receipt | match_artifact(pid, compiles, jits[-1], after[0])


def match_artifact(pid, compiles, jit, all_compiles):
    jit_meta = json.loads(jit.read_text(encoding='utf-8'))
    verify(jit_meta['pid'] == pid, f'wrong JIT PID: {jit}')
    jit_bin = jit.with_suffix('.bin')
    artifact = jit_bin.read_bytes()
    verify(0 <= jit_meta['entry'] < len(artifact), f'invalid JIT entry: {jit}')
    # Equal A1/A2 artifacts must not be misread as absent compile calls.
    matches = []
    for record in compiles or all_compiles:
        meta = json.loads(record.read_text(encoding='utf-8'))
        verify(meta['pid'] == pid, f'wrong compiler PID: {record}')
        if meta['entry'] == jit_meta['entry'] and record.with_suffix('.bin').read_bytes() == artifact:
            matches.append(record)
    verify(matches and (matches[-1] == compiles[-1] if compiles else len(matches) == 1),
           f'no unambiguous compiler output matches the loaded JIT: {jit}')
    source = matches[-1].with_suffix('.si')
    payload = source.read_bytes()
    return {'status': 'compiled' if compiles else 'reused-observed-output',
            'source': source.name, 'source_sha256': sha256(payload).hexdigest(),
            'canonical_source_sha256': sha256(canonical_source(payload)).hexdigest(),
            'loaded_artifact': jit_bin.name, 'loaded_artifact_sha256': sha256(artifact).hexdigest(),
            'entry': jit_meta['entry']}


def play(args, stage, game, board):
    output = args.output
    evidence, commands = output / 'capture', stage / 'commands'
    evidence.mkdir()
    commands.mkdir()
    log = game / 'tc-modloader-data/loader.log'
    env = sdk.private_env(stage, evidence, commands)
    sdk.require_closed()
    with sdk.private_process(game, env) as (process, pid):
        print(f'private PID {pid} in {stage}', flush=True)
        try:
            sdk.await_result(process, log, lambda text: True if
                         f'Save isolation applied: {stage / PROFILE}' in text else None)
            before, first = paired_visit(process, pid, log, evidence, 1, 'sandbox', ((), ()))
            expected = sha256(canonical_source(args.source.read_bytes())).hexdigest()
            verify(first.get('canonical_source_sha256') == expected, 'wrong or missing Sandbox source')
            visits = [first]
            (output / 'visits.json').write_text(json.dumps(visits, indent=2) + '\n', encoding='utf-8')
            print(json.dumps(first), flush=True)
            actions = []
            controls = ('run', 'pause', 'paused', 'reset', 'reset-cycle')
            for step, action in enumerate(controls):
                actions.append(sdk.control(process, log, commands, action, step))
                time.sleep(.4)
            (output / 'actions.json').write_text(json.dumps(actions, indent=2) + '\n', encoding='utf-8')
            run, pause, paused, reset, reset_cycle = (row['cycle'] for row in actions)
            verify(run < pause <= paused == reset and reset_cycle == -1,
                   f'unexpected run/pause/reset cycles: {run}, {pause}, {paused}, {reset}, {reset_cycle}')
            verify(snapshot(evidence) == before, 'simulation control changed the loaded artifact')
            print(json.dumps(actions), flush=True)
            if args.controls_only:
                verify(digest(board) == BOARD_DIGEST, 'Sandbox board was modified')
                return
            for number, level in enumerate(('and_gate', 'sandbox'), 2):
                actions.append(sdk.control(process, log, commands, f'switch-to-{level}', number + 3))
                (output / 'actions.json').write_text(json.dumps(actions, indent=2) + '\n', encoding='utf-8')
                before, visit = paired_visit(process, pid, log, evidence, number, level, before)
                visits.append(visit)
                (output / 'visits.json').write_text(json.dumps(visits, indent=2) + '\n', encoding='utf-8')
                print(json.dumps(visit), flush=True)
            verify(actions[-2]['generation'] < actions[-1]['generation'],
                   'board generation did not change')
            verify(all('canonical_source_sha256' in row for row in visits),
                   'switch observed only at Board model level; fresh JIT load unobserved')
            a1, b, a2 = (row['canonical_source_sha256'] for row in visits)
            verify(a1 == a2 == expected and b != a1, 'source identities do not match A → B → A')
        finally:
            if log.is_file():
                shutil.copyfile(log, output / 'loader.log')
            (output / 'private-inputs.json').write_text(json.dumps({
                'pid': pid, 'board_a': digest(board),
                'board_b': digest(game / 'campaign/and_gate/circuit.data'),
            }, indent=2) + '\n', encoding='utf-8')
    verify(digest(board) == BOARD_DIGEST, 'Sandbox board was modified')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('game', 'loader', 'recorder', 'driver', 'enter-board', 'board', 'source', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--controls-only', action='store_true',
                        help='verify first opening and run/pause/reset, then exit')
    args = parser.parse_args()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    with sdk.controller_lock('resident-board-control'):
        with tempfile.TemporaryDirectory(prefix='tc-resident-') as directory:
            stage = Path(directory)
            game, board = prepare(args, stage)
            play(args, stage, game, board)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError, pywintypes.error) as problem:
        sys.exit(str(problem))
