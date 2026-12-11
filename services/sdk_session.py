"""Isolate a pinned game and drive its resident tc-modloader SDK plugin."""

from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
from uuid import uuid4
from zipfile import ZIP_DEFLATED, ZipFile

from services.bench_sim import GAME_DIRECTORIES, GAME_EXE, GAME_LIBRARIES, SETTINGS

PROFILE = Path('home/AppData/Roaming/Turing Complete Mods/profiles/default')
BOARD = Path('schematics/architecture/Default/circuit.data')
PINNED = {
    GAME_EXE: '8875da0e88cc878cb0fce30cfb63d20c5500cae341608af4d786649b88c8eb21',
    'game_engine.dll': '0a4030b5f5538cc3682610ac3e7b39e8e31ec34f9aeafe7a1d036bfa33819166',
    'compile.dll': '95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec',
}
VISIT = re.compile(r'resident: level visit=(\d+) name=(\w+) pid=(\d+) event=(\d+)')
ACTION = re.compile(r'resident: action=(\d+) result=(-?\d+) cycle=(-?\d+) '
                    r'handle_status=(-?\d+) generation=(\d+)')


def verify(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def verify_game(game):
    for name, expected in PINNED.items():
        verify(digest(game / name) == expected, f'游戏构建不符：{game / name}')


def write_profile_settings(profile):
    settings = dict(SETTINGS) | {'setting_current_level': 'sandbox'}
    (profile / 'settings.txt').write_text(
        ''.join(f'{key} = {value}\n' for key, value in settings.items()), encoding='ascii')


def _package(game, name, dll, capabilities):
    manifest = {'format': 2, 'id': name, 'name': name, 'version': '0.1.0',
                'capabilities': capabilities,
                'native': {'api': 1, 'entry': 'native/driver.dll'}}
    with ZipFile(game / 'mods' / f'{name}.mod', 'x', ZIP_DEFLATED) as archive:
        archive.writestr('mod.json', json.dumps(manifest))
        archive.write(dll, 'native/driver.dll')


def stage_game(source, game, *, loader, driver, enter_board, compiler, recorder=None, llvm=None):
    verify_game(source)
    game.mkdir()
    for name in GAME_DIRECTORIES:
        shutil.copytree(source / name, game / name)
    for name in (GAME_EXE, *GAME_LIBRARIES):
        target = 'tc_game_engine.dll' if name == 'game_engine.dll' else name
        shutil.copyfile(source / name, game / target)
    for original, target in (
        (source / 'compile.dll', 'compile_real.dll'), (compiler, 'compile.dll'),
        (loader / 'tc-loader.dll', 'game_engine.dll'),
        (recorder, 'tc_bench_probe.dll'), (llvm, 'LLVM-C.dll'),
    ):
        if original is not None:
            shutil.copyfile(original, game / target)
    (game / 'mods').mkdir()
    resident = 'test.resident-board-control'
    enter = 'dev.enter-board'
    _package(game, resident, driver, ['log', 'events', 'services', 'game_handles',
                                     'symbol', 'symbol_alias'])
    _package(game, enter, enter_board, ['hook', 'log', 'symbol'])
    subprocess.run([loader / 'tcmod-cli.exe', game, 'apply', resident, enter], check=True)


@contextmanager
def controller_lock(owner):
    lock = Path(tempfile.gettempdir()) / 'tc-aa-e153ded0/controller.lock'
    lock.parent.mkdir(exist_ok=True)
    try:
        stream = lock.open('x', encoding='utf-8')
    except FileExistsError as problem:
        raise RuntimeError(f'实机控制锁已占用：{lock}') from problem
    try:
        with stream:
            stream.write(f'{owner} {os.getpid()}\n')
        yield
    finally:
        lock.unlink()


def private_env(stage, capture, commands):
    env = {key: value for key, value in os.environ.items() if not key.startswith('TC_')}
    env.update(USERPROFILE=str(stage / 'home'), APPDATA=str(stage / 'home/AppData/Roaming'),
               LOCALAPPDATA=str(stage / 'home/AppData/Local'), TC_BENCH_EVIDENCE=str(capture),
               TC_RESIDENT_COMMANDS=str(commands), TC_ENTER_BOARD_LOG='1')
    return env


def require_closed():
    processes = subprocess.run(
        ['tasklist.exe', '/FI', f'IMAGENAME eq {GAME_EXE}', '/FO', 'CSV', '/NH'],
        capture_output=True, check=True)
    verify(GAME_EXE.lower().encode('ascii') not in processes.stdout.lower(),
           '请先关闭正在运行的 Turing Complete；本工具不会替你关闭。')


@contextmanager
def private_process(game, env):
    import win32con
    import win32event
    import win32process
    import win32service

    name = 'TCResident-' + uuid4().hex
    # GLFW may show its window; never switch the interactive desktop.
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
            try:
                if win32event.WaitForSingleObject(process, 0) != win32event.WAIT_OBJECT_0:
                    win32process.TerminateProcess(process, 0)
                    verify(win32event.WaitForSingleObject(process, 10_000) ==
                           win32event.WAIT_OBJECT_0, f'private PID {pid} did not exit')
            finally:
                process.Close()
    finally:
        desktop.CloseDesktop()


def await_result(process, log, condition, *, timeout=18):
    import win32event

    end = time.monotonic() + timeout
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
