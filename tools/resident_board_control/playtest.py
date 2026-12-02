#!python3
"""Verify Sandbox → AND Gate → Sandbox and SDK simulation control on one private PID."""

import argparse
from contextlib import contextmanager
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from uuid import uuid4
from zipfile import ZIP_DEFLATED, ZipFile

import pywintypes
import win32con
import win32event
import win32process
import win32service

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from services.bench_evidence import canonical_source
from services.bench_sim import GAME_DIRECTORIES, GAME_EXE, GAME_LIBRARIES, SETTINGS

PROFILE = Path('home/AppData/Roaming/Turing Complete Mods/profiles/default')
BOARD = Path('schematics/architecture/Default/circuit.data')
PINNED = {
    GAME_EXE: '8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21',
    'game_engine.dll': '0a4030b5f5538cc3682610ac3e7b39e8e31ec34f9aeafe7a1d036bfa33819166',
    'compile.dll': '95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec',
}
BOARD_DIGEST = '94e3abd542d212b184f0f4ca94c693ff956669b255b33498555068d0b1c21f6e'
SOURCE_DIGEST = '50ce3bf9ace5dcd227f4cb20f73ee874d1cabad834ddda76d04cd36eeeb821f1'
VISIT = re.compile(r'resident: level visit=(\d+) name=(\w+) pid=(\d+) event=(\d+)')
ACTION = re.compile(r'resident: action=(\d+) result=(-?\d+) cycle=(-?\d+) '
                    r'handle_status=(-?\d+) generation=(\d+)')


def verify(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def package(game, name, dll, capabilities):
    manifest = {'format': 2, 'id': name, 'name': name, 'version': '0.1.0',
                'capabilities': capabilities,
                'native': {'api': 1, 'entry': 'native/driver.dll'}}
    with ZipFile(game / 'mods' / f'{name}.mod', 'x', ZIP_DEFLATED) as archive:
        archive.writestr('mod.json', json.dumps(manifest))
        archive.write(dll, 'native/driver.dll')


def prepare(args, stage):
    game = stage / 'game'
    game.mkdir()
    for name, expected in PINNED.items():
        verify(digest(args.game / name) == expected, f'wrong build: {name}')
    verify(digest(args.board) == BOARD_DIGEST, 'wrong private Sandbox fixture')
    verify(digest(args.source) == SOURCE_DIGEST, 'wrong private Sandbox source fixture')
    for name in GAME_DIRECTORIES:
        shutil.copytree(args.game / name, game / name)
    for name in (GAME_EXE, *GAME_LIBRARIES):
        target = 'tc_game_engine.dll' if name == 'game_engine.dll' else name
        shutil.copyfile(args.game / name, game / target)
    shutil.copyfile(args.game / 'compile.dll', game / 'compile_real.dll')
    shutil.copyfile(args.recorder, game / 'compile.dll')
    shutil.copyfile(args.loader / 'tc-loader.dll', game / 'game_engine.dll')
    (game / 'mods').mkdir()
    package(game, 'test.resident-board-control', args.driver,
            ['log', 'events', 'services', 'game_handles', 'symbol', 'symbol_alias'])
    package(game, 'dev.enter-board', args.enter_board, ['hook', 'log', 'symbol'])
    subprocess.run([args.loader / 'tcmod-cli.exe', game, 'apply',
                    'test.resident-board-control', 'dev.enter-board'], check=True)
    board = stage / PROFILE / BOARD
    board.parent.mkdir(parents=True)
    shutil.copyfile(args.board, board)
    settings = '\n'.join(f'{key} = {value}' for key, value in SETTINGS)
    (stage / PROFILE / 'settings.txt').write_text(
        settings + '\nsetting_current_level = sandbox\n', encoding='ascii')
    return game, board


@contextmanager
def private_process(game, env):
    name = 'TCResident-' + uuid4().hex
    # Never switch the interactive desktop. GLFW may show its window after launch.
    desktop = win32service.CreateDesktop(name, 0, win32con.DESKTOP_CREATEWINDOW |
                                         win32con.DESKTOP_READOBJECTS |
                                         win32con.DESKTOP_WRITEOBJECTS, None)
    try:
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = name
        executable = str(game / GAME_EXE)
        process, thread, pid, _ = win32process.CreateProcess(
            executable, subprocess.list2cmdline([executable]), None, None, False,
            win32con.CREATE_UNICODE_ENVIRONMENT, env, str(game), startup)
        thread.Close()
        try:
            yield process, pid
        finally:
            if win32event.WaitForSingleObject(process, 0) != win32event.WAIT_OBJECT_0:
                win32process.TerminateProcess(process, 0)
                verify(win32event.WaitForSingleObject(process, 10_000) ==
                       win32event.WAIT_OBJECT_0, f'private PID {pid} did not exit')
            process.Close()
    finally:
        desktop.CloseDesktop()


def await_result(process, log, condition):
    end = time.monotonic() + 18
    while time.monotonic() < end:
        verify(win32event.WaitForSingleObject(process, 0) != win32event.WAIT_OBJECT_0,
               'private game process exited')
        text = log.read_text(encoding='utf-8', errors='replace') if log.exists() else ''
        verify('resident: unexpected' not in text, 'wrong level identity')
        verify('Native failed' not in text and 'Plugin callback threw' not in text,
               'SDK driver reported a failure')
        result = condition(text)
        if result is not None:
            return result
        time.sleep(.05)
    raise RuntimeError(f'timed out waiting for evidence: {log}')


def snapshot(evidence):
    verify(not (evidence / 'failed.txt').exists(), 'native evidence capture failed')
    return tuple(tuple(sorted(evidence.glob(f'{kind}-*.json')))
                 for kind in ('compile', 'jit'))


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

    after, level_events = await_result(process, log, check)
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


def control(process, log, commands, name, action):
    (commands / name).touch(exist_ok=False)

    def check(text):
        for receipt in ACTION.findall(text):
            index, status, cycle, handle, generation = map(int, receipt)
            if index == action:
                verify(status == handle == 0, f'{name} failed: {receipt}')
                return {'command': name, 'cycle': cycle, 'generation': generation}
        return None

    return await_result(process, log, check)


def play(args, stage, game, board):
    output = args.output
    evidence, commands = output / 'capture', stage / 'commands'
    evidence.mkdir()
    commands.mkdir()
    log = game / 'tc-modloader-data/loader.log'
    env = {key: value for key, value in os.environ.items() if not key.startswith('TC_')}
    env.update(USERPROFILE=str(stage / 'home'), APPDATA=str(stage / 'home/AppData/Roaming'),
               LOCALAPPDATA=str(stage / 'home/AppData/Local'), TC_BENCH_EVIDENCE=str(evidence),
               TC_RESIDENT_COMMANDS=str(commands), TC_ENTER_BOARD_LOG='1')
    processes = subprocess.run(
        ['tasklist.exe', '/FI', f'IMAGENAME eq {GAME_EXE}', '/FO', 'CSV', '/NH'],
        capture_output=True, check=True)
    verify(GAME_EXE.lower().encode('ascii') not in processes.stdout.lower(),
           'a Turing Complete process is already running')
    with private_process(game, env) as (process, pid):
        print(f'private PID {pid} in {stage}', flush=True)
        try:
            await_result(process, log, lambda text: True if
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
                actions.append(control(process, log, commands, action, step))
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
                actions.append(control(process, log, commands, f'switch-to-{level}', number + 3))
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
    lock = Path(tempfile.gettempdir()) / 'tc-aa-e153ded0/controller.lock'
    held = False
    try:
        with lock.open('x', encoding='ascii') as stream:
            held = True
            stream.write(f'resident-board-control {os.getpid()}\n')
        with tempfile.TemporaryDirectory(prefix='tc-resident-') as directory:
            stage = Path(directory)
            game, board = prepare(args, stage)
            play(args, stage, game, board)
    finally:
        if held:
            lock.unlink()


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError, pywintypes.error) as problem:
        sys.exit(str(problem))
