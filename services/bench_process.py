"""Own one process launched for a bench_sim private run."""

from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import os
from pathlib import Path
import re
import subprocess

from libs import winmem
from services import simctl
from services.bench_sim import BenchError, GAME_EXE, Plan


_WAIT_OBJECT_0 = 0
_PROCESS_TERMINATE = 0x0001
_SYNCHRONIZE = 0x00100000
_WM_CLOSE = 0x0010


def refuse_running_game() -> None:
    pid = winmem.find_pid(GAME_EXE)
    if pid:
        raise BenchError(f'Turing Complete 已在运行（PID {pid}）；未向它发送任何操作')


def _target_base(pid: int, expected: Path) -> int:
    base, module = winmem.find_module(pid, GAME_EXE)
    if not base or module is None or Path(module).resolve() != expected:
        raise BenchError(f'PID {pid} 不是本次启动的私有游戏：{expected}')
    return base


def _close(pid: int, expected: Path, handle: int) -> None:
    kernel = winmem.k32
    wait = kernel.WaitForSingleObject
    wait.argtypes = (wintypes.HANDLE, wintypes.DWORD)
    wait.restype = wintypes.DWORD
    if wait(handle, 0) == _WAIT_OBJECT_0:
        return
    _target_base(pid, expected)
    hwnd = simctl.find_game_window(pid)
    if hwnd:
        post = ctypes.windll.user32.PostMessageW
        post.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
        post.restype = wintypes.BOOL
        if post(hwnd, _WM_CLOSE, 0, 0) and wait(handle, 12_000) == _WAIT_OBJECT_0:
            return
    # The handle was opened for this exact private EXE, so PID reuse cannot
    # turn cleanup into a termination of another game.
    terminate = kernel.TerminateProcess
    terminate.argtypes = (wintypes.HANDLE, wintypes.UINT)
    terminate.restype = wintypes.BOOL
    if not terminate(handle, 1) or wait(handle, 5_000) != _WAIT_OBJECT_0:
        raise BenchError(f'无法关闭私有游戏 PID {pid}：{expected}')


@contextmanager
def launch(plan: Plan, loader: Path, probe_dll: Path, evidence: Path):
    """Launch the prepared game, return (pid, base, handle), then close it."""
    refuse_running_game()
    expected = (plan.run_dir / plan.exe.target).resolve(strict=True)
    home = plan.run_dir / 'home'
    pairs = {'USERPROFILE': home, 'APPDATA': home / 'AppData/Roaming',
             'LOCALAPPDATA': home / 'AppData/Local', 'TC_BENCH_EVIDENCE': evidence}
    env = os.environ | {key: str(value) for key, value in pairs.items()}
    argv = [str(loader), '--exe', str(expected), '--dll', str(probe_dll),
            '--cfg', str(plan.run_dir / 'plan.json')]
    with (plan.run_dir / 'loader.log').open('wb') as log:
        returned = subprocess.run(argv, env=env, cwd=expected.parent, stdout=log,
                                  stderr=subprocess.STDOUT, timeout=45, check=False)
    log_path = plan.run_dir / 'loader.log'
    if returned.returncode:
        raise BenchError(f'tc_loader 退出 {returned.returncode}：{log_path}')
    pids = {int(item) for item in re.findall(rb'\bpid=([0-9]+)\b', log_path.read_bytes())}
    if len(pids) != 1:
        raise BenchError(f'tc_loader 没给出唯一的私有 PID：{log_path}')
    pid = pids.pop()
    kernel = winmem.k32
    rights = winmem.PROCESS_QUERY_INFO | winmem.PROCESS_VM_READ | _SYNCHRONIZE | _PROCESS_TERMINATE
    handle = kernel.OpenProcess(rights, False, pid)
    if not handle:
        raise BenchError(f'无法打开当次私有进程 PID {pid}：{log_path}')
    try:
        base = _target_base(pid, expected)
        try:
            yield pid, base, handle
        finally:
            _close(pid, expected, handle)
    finally:
        kernel.CloseHandle(handle)
