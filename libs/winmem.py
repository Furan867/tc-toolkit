#!python3
"""跨脚本共用的 Windows 进程 / 内存访问工具。

这些函数原本散在 `catch_compile_source.py` 里，但被多个脚本 import。那个脚本
已经因为「调试器 + 硬件断点」方案崩了两次游戏而废弃，公共部分因此提取到这里 ——
废弃脚本自己反过来依赖本模块（废弃的是方案，不是这些只读的底层函数）。

**约定：本模块的所有函数只读目标进程** —— 不写内存、不改线程上下文、不附加调试器。
"""
from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import pathlib
import subprocess
import sys

from libs import tc_common

# Windows 下 stdout 走管道时默认按 locale(GBK) 编码，输出里的 ✅/❌ 会抛
# UnicodeEncodeError 把流程打断。统一在这里处理一次。
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

PROCESS_QUERY_INFO = 0x0400
PROCESS_QUERY_LIMITED_INFO = 0x1000
PROCESS_VM_READ = 0x0010
THREAD_ALL_ACCESS = 0x001F0FFF

MEM_COMMIT = 0x1000
MEM_IMAGE = 0x1000000
PAGE_EXEC_MASK = 0x10 | 0x20 | 0x40 | 0x80     # EXECUTE / _READ / _READWRITE / _WRITECOPY
PAGE_GUARD = 0x100


_TH32CS_SNAPPROCESS = 0x02
_TH32CS_SNAPMODULE = 0x08
_TH32CS_SNAPMODULE32 = 0x10
_ERROR_NO_MORE_FILES = 18
_ERROR_BAD_LENGTH = 24
_ERROR_INVALID_PARAMETER = 87
_INVALID_HANDLE_VALUE = wt.HANDLE(-1).value


class _PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD), ("cntUsage", wt.DWORD),
        ("th32ProcessID", wt.DWORD), ("th32DefaultHeapID", ctypes.c_size_t),
        ("th32ModuleID", wt.DWORD), ("cntThreads", wt.DWORD),
        ("th32ParentProcessID", wt.DWORD), ("pcPriClassBase", wt.LONG),
        ("dwFlags", wt.DWORD), ("szExeFile", wt.WCHAR * 260),
    ]


class _MODULEENTRY32W(ctypes.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD), ("th32ModuleID", wt.DWORD),
        ("th32ProcessID", wt.DWORD), ("GlblcntUsage", wt.DWORD),
        ("ProccntUsage", wt.DWORD), ("modBaseAddr", ctypes.c_void_p),
        ("modBaseSize", wt.DWORD), ("hModule", wt.HMODULE),
        ("szModule", wt.WCHAR * 256), ("szExePath", wt.WCHAR * 260),
    ]


class THREADENTRY32(ctypes.Structure):
    _fields_ = [("dwSize", wt.DWORD), ("cntUsage", wt.DWORD),
                ("th32ThreadID", wt.DWORD), ("th32OwnerProcessID", wt.DWORD),
                ("tpBasePri", ctypes.c_long), ("tpDeltaPri", ctypes.c_long),
                ("dwFlags", wt.DWORD)]


class MBI(ctypes.Structure):
    """MEMORY_BASIC_INFORMATION (x64)。

    ⚠️ 字段宽度必须逐个对齐：BaseAddress / AllocationBase / RegionSize 是 8 字节，
    AllocationProtect / State / Protect / Type 是 4 字节，PartitionId 是 2 字节
    （后面还有 2 字节填充，ctypes 自己会补）。宽度写错的话整个结构的偏移全歪。
    """
    _fields_ = [("BaseAddress", ctypes.c_ulonglong),
                ("AllocationBase", ctypes.c_ulonglong),
                ("AllocationProtect", ctypes.c_uint32),
                ("PartitionId", ctypes.c_uint16),
                ("RegionSize", ctypes.c_ulonglong),
                ("State", ctypes.c_uint32),
                ("Protect", ctypes.c_uint32),
                ("Type", ctypes.c_uint32)]


k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.OpenProcess.restype = wt.HANDLE
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.ReadProcessMemory.restype = wt.BOOL
k32.CloseHandle.argtypes = [wt.HANDLE]
k32.CloseHandle.restype = wt.BOOL
k32.CreateToolhelp32Snapshot.argtypes = [wt.DWORD, wt.DWORD]
k32.CreateToolhelp32Snapshot.restype = wt.HANDLE
k32.Process32FirstW.argtypes = [wt.HANDLE, ctypes.POINTER(_PROCESSENTRY32W)]
k32.Process32FirstW.restype = wt.BOOL
k32.Process32NextW.argtypes = k32.Process32FirstW.argtypes
k32.Process32NextW.restype = wt.BOOL
k32.Module32FirstW.argtypes = [wt.HANDLE, ctypes.POINTER(_MODULEENTRY32W)]
k32.Module32FirstW.restype = wt.BOOL
k32.Module32NextW.argtypes = k32.Module32FirstW.argtypes
k32.Module32NextW.restype = wt.BOOL
k32.QueryFullProcessImageNameW.argtypes = [
    wt.HANDLE, wt.DWORD, wt.LPWSTR, ctypes.POINTER(wt.DWORD),
]
k32.QueryFullProcessImageNameW.restype = wt.BOOL
k32.VirtualQueryEx.argtypes = [wt.HANDLE, ctypes.c_void_p,
                               ctypes.POINTER(MBI), ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t


def find_pid(name=tc_common.GAME_EXE_NAME):
    """按可执行文件名查 PID（不硬编码）。

    ⚠️ 用 subprocess 直接传参数列表，**不要**写成 shell 命令 —— 在 Git Bash 里
    `tasklist /FI ...` 的 `/FI` 会被 MSYS 当成路径转换成 `D:/opt/Git/FI`，命令直接失败。
    """
    try:
        out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {name}",
                              "/FO", "CSV", "/NH"],
                             capture_output=True, text=True).stdout.strip()
    except OSError:
        return None
    if not out.startswith('"'):
        return None
    try:
        return int(out.split('","')[1])
    except (IndexError, ValueError):
        return None


def _snapshot_entries(flags, pid, entry_type, first, next_entry):
    # The module list may change during a snapshot. Other failures are not an empty list.
    for _ in range(8):
        snapshot = k32.CreateToolhelp32Snapshot(flags, pid)
        if snapshot != _INVALID_HANDLE_VALUE:
            break
        error = ctypes.get_last_error()
        if error != _ERROR_BAD_LENGTH:
            raise ctypes.WinError(error)
    else:
        raise ctypes.WinError(_ERROR_BAD_LENGTH)

    try:
        entry = entry_type()
        entry.dwSize = ctypes.sizeof(entry)
        read_entry = first
        while read_entry(snapshot, ctypes.byref(entry)):
            yield entry
            entry = entry_type()
            entry.dwSize = ctypes.sizeof(entry)
            read_entry = next_entry
        error = ctypes.get_last_error()
        if error != _ERROR_NO_MORE_FILES:
            raise ctypes.WinError(error)
    finally:
        k32.CloseHandle(snapshot)


def process_image(pid: int) -> pathlib.Path | None:
    handle = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFO, False, pid)
    if not handle:
        error = ctypes.get_last_error()
        if error == _ERROR_INVALID_PARAMETER:
            return None
        raise ctypes.WinError(error)
    try:
        size = wt.DWORD(32768)
        path = ctypes.create_unicode_buffer(size.value)
        if not k32.QueryFullProcessImageNameW(handle, 0, path, ctypes.byref(size)):
            raise ctypes.WinError(ctypes.get_last_error())
        return pathlib.Path(path.value)
    finally:
        k32.CloseHandle(handle)


def process_ids(executable: pathlib.Path) -> list[int]:
    """Find every process for an executable path. Enumeration errors propagate."""
    executable = executable.resolve()
    entries = _snapshot_entries(
        _TH32CS_SNAPPROCESS, 0, _PROCESSENTRY32W,
        k32.Process32FirstW, k32.Process32NextW,
    )
    pids = []
    for entry in entries:
        if entry.szExeFile.casefold() == executable.name.casefold():
            pid = entry.th32ProcessID
            image = process_image(pid)
            if image is not None and image.resolve() == executable:
                pids.append(pid)
    return pids


def _module_entries(pid: int):
    return _snapshot_entries(
        _TH32CS_SNAPMODULE | _TH32CS_SNAPMODULE32, pid, _MODULEENTRY32W,
        k32.Module32FirstW, k32.Module32NextW,
    )


def snapshot_modules(pid: int) -> list[tuple[str, int, pathlib.Path]]:
    """Read names, bases and paths from one module snapshot."""
    return [(entry.szModule, entry.modBaseAddr, pathlib.Path(entry.szExePath))
            for entry in _module_entries(pid)]


def find_module(pid, module_name):
    """枚举进程模块，返回 (基址, 完整路径)；没找到返回 (None, None)。"""
    from contextlib import closing

    try:
        with closing(_module_entries(pid)) as entries:
            for entry in entries:
                if entry.szModule.casefold() == module_name.casefold():
                    return entry.modBaseAddr, entry.szExePath
    except OSError:
        pass
    return None, None


def list_threads(pid):
    TH32CS_SNAPTHREAD = 0x4
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
    if snap == wt.HANDLE(-1).value:
        return []
    e = THREADENTRY32()
    e.dwSize = ctypes.sizeof(THREADENTRY32)
    out = []
    try:
        ok = k32.Thread32First(snap, ctypes.byref(e))
        while ok:
            if e.th32OwnerProcessID == pid:
                out.append(e.th32ThreadID)
            ok = k32.Thread32Next(snap, ctypes.byref(e))
    finally:
        k32.CloseHandle(snap)
    return out


def rpm(h, addr, size):
    """ReadProcessMemory；失败返回 None。"""
    if size <= 0:
        return b""
    buf = ctypes.create_string_buffer(size)
    got = ctypes.c_size_t(0)
    if not k32.ReadProcessMemory(h, ctypes.c_void_p(addr), buf, size, ctypes.byref(got)):
        return None
    return buf.raw[:got.value]


def open_process(pid):
    return k32.OpenProcess(PROCESS_QUERY_INFO | PROCESS_VM_READ, False, pid)


def iter_exec_regions(h, skip_image=False, max_region=128 * 1024 * 1024):
    """枚举可执行内存区，产出 (基址, 区类型, 内容)。

    JIT 代码住在 MEM_MAPPED + RWX 的区里；IMAGE 区（exe/dll）默认也扫。
    超过 max_region 的区不整体读（太慢，且实测 JIT 区都是几百 KB）。
    """
    mbi = MBI()
    size = ctypes.sizeof(mbi)
    addr = 0
    limit = 0x7FFFFFFFFFFF
    while addr < limit:
        if not k32.VirtualQueryEx(h, ctypes.c_void_p(addr), ctypes.byref(mbi), size):
            break
        base, rsize = mbi.BaseAddress, mbi.RegionSize
        if rsize == 0:
            break
        if (mbi.State == MEM_COMMIT
                and (mbi.Protect & PAGE_EXEC_MASK)
                and not (mbi.Protect & PAGE_GUARD)
                and rsize <= max_region
                and not (skip_image and mbi.Type == MEM_IMAGE)):
            data = rpm(h, base, rsize)
            if data:
                yield base, mbi.Type, data
        addr = base + rsize
