#!python3
"""Deploy and verify the compiler forwarder in the registered Steam installation."""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import re
import shutil
import sys
import tempfile
import time
from contextlib import ExitStack, contextmanager
from ctypes import wintypes
from dataclasses import dataclass
from pathlib import Path
from typing import BinaryIO

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from libs import tc_common

if os.name == "nt":
    from libs import winmem

_BUILD_ID = "25294874"
_FACTORY_SHA256 = "95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec"
_ACTIVE = tc_common.GAME_DLL_NAME
_FACTORY = tc_common.GAME_REAL_DLL_NAME
_LLVM = "LLVM-C.dll"
_INI = "opt.ini"
_DEPLOY_ORDER = (_FACTORY, _LLVM, _INI, _ACTIVE)
_RESTORE_ORDER = (_ACTIVE, _INI, _LLVM, _FACTORY)
_RECEIPT = "deployment.json"
_Digests = dict[str, str | None]
_HIR_KEYS = ("exclusive_buses", "fold_bit_broadcasts", "division_demand", "multiply_demand")
_CONFIGURATIONS = ("ref", "four", "four-decoder", "decoder-selection", "clustered-selection",
                   "host-bmi", "general", "fast-tick")


@dataclass(frozen=True)
class SteamInstall:
    directory: Path
    root: Path

    @property
    def exe(self) -> Path:
        return self.directory / tc_common.GAME_EXE_NAME

    def slots(self) -> dict[str, Path]:
        return {name: (self.root if name == _INI else self.directory) / name
                for name in _DEPLOY_ORDER}

    def require_reviewed_build(self) -> None:
        build_id = tc_common.steam_build_id(self.directory)
        if build_id != _BUILD_ID:
            raise RuntimeError(f"Steam 构建为 {build_id!r}，本轮只支持 {_BUILD_ID}。")

    def require_closed(self) -> None:
        pids = winmem.process_ids(self.exe)
        if pids:
            raise RuntimeError(f"Steam 游戏仍在运行（PID {pids}）。请先退出或运行 close。")


@contextmanager
def _exclusive_steam_command():
    # Separate pwsh sessions must not update the same Steam installation together.
    kernel = winmem.k32
    create_mutex = kernel.CreateMutexW
    create_mutex.argtypes = [ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR]
    create_mutex.restype = wintypes.HANDLE
    ctypes.set_last_error(0)
    handle = create_mutex(None, True, f"Local\\tc-toolkit-steam-{tc_common.STEAM_APP_ID}")
    last_error = ctypes.get_last_error()
    if not handle:
        raise ctypes.WinError(last_error)
    try:
        if last_error == 183:  # ERROR_ALREADY_EXISTS
            raise RuntimeError("另一个 Steam 部署命令正在运行。")
        yield
    finally:
        kernel.CloseHandle(handle)


def _digest(path: Path) -> str | None:
    if path.is_symlink():
        raise RuntimeError(f"需要普通文件，不能使用符号链接：{path}")
    try:
        with path.open("rb") as stream:
            return hashlib.file_digest(stream, "sha256").hexdigest()
    except FileNotFoundError:
        return None


def _snapshot(slots: dict[str, Path]) -> _Digests:
    return {name: _digest(path) for name, path in slots.items()}


def _assert_state(actual: _Digests, expected: _Digests, slots: dict[str, Path],
                  context: str) -> None:
    for name, digest in expected.items():
        if actual[name] != digest:
            raise RuntimeError(f"{context}：{slots[name]}，预期 {digest}，实际 {actual[name]}。")


def _require_file_sha256(path: Path) -> str:
    digest = _digest(path)
    if digest is None:
        raise FileNotFoundError(f"缺少文件：{path}")
    return digest


def _set_ini_options(data: bytes, options: dict[str, str]) -> bytes:
    # An ANSI round trip retains both legacy code-page bytes and UTF-8 comments.
    if data.startswith(b"\xff\xfe"):
        bom, encoding = b"\xff\xfe", "utf-16-le"
    elif data.startswith(b"\xfe\xff"):
        bom, encoding = b"\xfe\xff", "utf-16-be"
    else:
        bom = b"\xef\xbb\xbf" if data.startswith(b"\xef\xbb\xbf") else b""
        encoding = "latin-1"
    text = data[len(bom):].decode(encoding)
    newline = "\r\n" if "\r\n" in text else "\n"
    if bom == b"\xef\xbb\xbf" and re.match(r"^[ \t]*\[", text):
        # Win32 profile APIs cannot see a section immediately following a UTF-8 BOM.
        text = newline + text
    sections = list(re.finditer(r"(?m)^[ \t]*\[([^\]\r\n]+)\][^\r\n]*", text))
    opt = [index for index, section in enumerate(sections)
           if section[1].strip().casefold() == "opt"]
    if len(opt) > 1:
        raise RuntimeError("opt.ini 有重复的 [opt] 段。")
    if not opt:
        if text and not text.endswith("\n"):
            text += newline
        text += f"[opt]{newline}"
        return bom + (text + _ini_assignments(options, newline)).encode(encoding)

    index = opt[0]
    start = sections[index].end()
    end = sections[index + 1].start() if index + 1 < len(sections) else len(text)
    edited = set()

    def replace_option(match: re.Match[str]) -> str:
        indent, key, separator, old_value, line_end = match.groups()
        name = key.casefold()
        if name not in options:
            return match[0]
        edited.add(name)
        # Win32 includes inline comments in the value. Keep their text on a separate line.
        comment = re.search(r"([;#].*)", old_value)
        prefix = f"{indent}{comment[1]}{line_end or newline}" if comment else ""
        value = options[name]
        return f"{prefix}{indent}{key}{separator}{value}{line_end}"

    body = re.sub(r"(?m)^([ \t]*)([\w]+)([ \t]*=[ \t]*)([^\r\n]*)(\r?\n|$)",
                  replace_option, text[start:end])
    missing = {name: value for name, value in options.items() if name not in edited}
    if missing:
        header_end = "\r\n" if body.startswith("\r\n") else "\n"
        if not body:
            header_end = newline
        body = header_end + _ini_assignments(missing, header_end) + body.removeprefix(header_end)
    return bom + (text[:start] + body + text[end:]).encode(encoding)


def _ini_assignments(options: dict[str, str], newline: str) -> str:
    return "".join(f"{key} = {value}{newline}" for key, value in options.items())


def _read_opt_value(path: Path, key: str) -> str:
    api = winmem.k32.GetPrivateProfileStringA
    api.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p,
                    wintypes.DWORD, ctypes.c_char_p]
    api.restype = wintypes.DWORD
    buffer = ctypes.create_string_buffer(260)
    size = api(b"opt", key.encode("ascii"), b"", buffer, len(buffer), str(path).encode("mbcs"))
    if size == len(buffer) - 1:
        raise RuntimeError(f"{path} 的 [opt] {key} 超出转发层的路径长度限制。")
    return buffer.value.decode("mbcs")


def configure(install: SteamInstall, profile: str) -> None:
    install.require_reviewed_build()
    slots = install.slots()
    _require_hook_for_root(slots[_ACTIVE], install.root)
    path = slots[_INI]
    if path.is_symlink():
        raise RuntimeError(f"需要普通文件，不能使用符号链接：{path}")
    before = path.read_bytes()
    ours = profile != "ref"
    options = {"compiler": "ours_with_fallback" if ours else "ref", "rewrite": "off"}
    options.update({key: "on" if ours else "off" for key in _HIR_KEYS})
    clustered = profile in ("clustered-selection", "host-bmi", "general", "fast-tick")
    selection = clustered or profile == "decoder-selection"
    options["decoder_dispatch"] = "on" if selection or profile == "four-decoder" else "off"
    options["selection_networks"] = "on" if selection else "off"
    options["clustered_decoder_dispatch"] = "on" if clustered else "off"
    options["recover_bit_lanes"] = "on" if profile == "general" else "off"
    options["host_bmi_codegen"] = "on" if profile in ("host-bmi", "general", "fast-tick") else "off"
    options["field_dispatch"] = "on" if profile == "fast-tick" else "off"
    if ours:
        options["stdlib"] = "on"
    after = _set_ini_options(before, options)

    with tempfile.TemporaryDirectory(prefix=".tc-steam-", dir=path.parent) as temp:
        staged = Path(temp) / path.name
        staged.write_bytes(after)
        for key, expected in options.items():
            if _read_opt_value(staged, key) != expected:
                raise RuntimeError(f"{path} 的 [opt] {key} 无法按预期读取。")
        if ours:
            override = _read_opt_value(staged, "toolkit_root")
            root = Path(override) if override else install.root
            prefix = root / "simplexc" / "corpus" / "stdlib_prefix.si"
            if (not root.is_absolute() or len(str(prefix).encode("mbcs")) >= 260
                    or not prefix.is_file()):
                raise RuntimeError(f"找不到有效的 stdlib：{prefix}。请将 [opt] toolkit_root 指向"
                                   "包含该文件的绝对路径，或将它清空以使用工具树根目录。")
        original_digest = hashlib.sha256(before).hexdigest()
        if _digest(path) != original_digest:
            raise RuntimeError(f"配置写入前已变化：{path}。请重试。")
        if before != after:
            staged.replace(path)
    print(f"已配置 {profile}：{path}。下次编译生效。")


def _require_x64_dll_header(stream: BinaryIO, path: Path) -> None:
    dos = stream.read(64)
    if len(dos) == 64 and dos[:2] == b"MZ":
        stream.seek(int.from_bytes(dos[60:64], "little"))
        coff = stream.read(24)
        if (len(coff) == 24 and coff[:4] == b"PE\0\0"
                and int.from_bytes(coff[4:6], "little") == 0x8664
                and int.from_bytes(coff[22:24], "little") & 0x2000):
            stream.seek(0)
            return
    raise RuntimeError(f"需要 x64 PE DLL：{path}")


def _require_hook_for_root(hook: Path, root: Path) -> str:
    with hook.open("rb") as stream:
        _require_x64_dll_header(stream, hook)
        data = stream.read()
    marker = str(root).replace("\\", "/").encode("utf-8") + b"\\opt.ini\0"
    if marker not in data:
        raise RuntimeError(f"{hook} 需要是为 {root} 构建的普通 hook。")
    digest = hashlib.sha256(data).hexdigest()
    if digest == _FACTORY_SHA256:
        raise RuntimeError(f"{hook} 是原厂 DLL，不能作为转发层。")
    return digest


def _require_llvm(llvm: Path) -> str:
    with llvm.open("rb") as stream:
        _require_x64_dll_header(stream, llvm)
        return hashlib.file_digest(stream, "sha256").hexdigest()


def _copy_checked(source: Path, destination: Path, expected: str) -> None:
    shutil.copy2(source, destination)
    copied = _digest(destination)
    if copied != expected:
        raise RuntimeError(f"复制摘要不符：{source} → {destination}，预期 {expected}，实际 {copied}。")


def _write_receipt(backup: Path, install: SteamInstall,
                   before: _Digests, deployed: _Digests) -> Path:
    receipt = backup / _RECEIPT
    payload = {
        "steam_build_id": _BUILD_ID,
        "game_directory": str(install.directory),
        "toolkit_root": str(install.root),
        "before_sha256": before,
        "deployed_sha256": deployed,
    }
    receipt.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return receipt


def _read_receipt(receipt: Path, install: SteamInstall) -> tuple[_Digests, _Digests]:
    data = json.loads(receipt.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise RuntimeError(f"部署收据格式错误：{receipt}")
    if (data.get("steam_build_id") != _BUILD_ID
            or data.get("game_directory") != str(install.directory)
            or data.get("toolkit_root") != str(install.root)):
        raise RuntimeError(f"部署收据与当前 Steam 安装或工具树不匹配：{receipt}")
    states = []
    for key in ("before_sha256", "deployed_sha256"):
        state = data.get(key)
        if not isinstance(state, dict) or set(state) != set(_DEPLOY_ORDER):
            raise RuntimeError(f"部署收据缺少文件摘要：{receipt}")
        for digest in state.values():
            if digest is not None and (not isinstance(digest, str)
                                       or re.fullmatch(r"[0-9a-f]{64}", digest) is None):
                raise RuntimeError(f"部署收据有无效 SHA-256：{receipt}")
        states.append(state)
    before, deployed = states
    if (before[_ACTIVE] is None or deployed[_FACTORY] != _FACTORY_SHA256
            or None in deployed.values()):
        raise RuntimeError(f"部署收据中的编译器状态无效：{receipt}")
    return before, deployed


def _apply(install: SteamInstall, before: _Digests, after: _Digests,
           sources: dict[str, Path], order: tuple[str, ...]) -> None:
    slots = install.slots()
    with ExitStack() as temps:
        staged = {}
        changed = [name for name in order if before[name] != after[name]]
        for name in changed:
            digest = after[name]
            if digest is not None:
                temp = temps.enter_context(tempfile.TemporaryDirectory(
                    prefix=".tc-steam-", dir=slots[name].parent,
                ))
                candidate = Path(temp) / name
                _copy_checked(sources[name], candidate, digest)
                staged[name] = candidate
        _assert_state(_snapshot(slots), before, slots, "写入前文件已变化")
        install.require_reviewed_build()
        install.require_closed()
        for name in changed:
            if name in staged:
                staged[name].replace(slots[name])
            else:
                slots[name].unlink()
        _assert_state(_snapshot(slots), after, slots, "写入后摘要不符")


def deploy(install: SteamInstall, hook: Path, llvm: Path, backup: Path) -> None:
    install.require_reviewed_build()
    install.require_closed()
    slots = install.slots()
    before = _snapshot(slots)
    if before[_ACTIVE] is None:
        raise RuntimeError(f"缺少 {slots[_ACTIVE]}。")
    factory = _ACTIVE if before[_FACTORY] is None else _FACTORY
    if before[factory] != _FACTORY_SHA256:
        raise RuntimeError(f"原厂 DLL 摘要不符：{slots[factory]}，实际 {before[factory]}。")

    ini = slots[_INI] if before[_INI] is not None else install.root / "opt.ini.example"
    ref_ini = _set_ini_options(ini.read_bytes(), {"compiler": "ref", "decoder_dispatch": "off"})
    deployed = {
        _ACTIVE: _require_hook_for_root(hook, install.root),
        _FACTORY: _FACTORY_SHA256,
        _LLVM: _require_llvm(llvm),
        _INI: hashlib.sha256(ref_ini).hexdigest(),
    }
    backup = backup.resolve()
    if backup.is_relative_to(install.directory):
        raise RuntimeError("备份目录须在游戏目录之外。")
    backup.mkdir(parents=True, exist_ok=False)
    for name in _DEPLOY_ORDER:
        digest = before[name]
        if digest is not None and digest != deployed[name]:
            _copy_checked(slots[name], backup / name, digest)
    next_ini = backup / "opt.deployed.ini"
    next_ini.write_bytes(ref_ini)
    receipt = _write_receipt(backup, install, before, deployed)
    print(f"部署收据（含备份 SHA-256）：{receipt}", flush=True)

    try:
        _apply(install, before, deployed, {
            _ACTIVE: hook, _FACTORY: slots[factory], _LLVM: llvm, _INI: next_ini,
        }, _DEPLOY_ORDER)
    except (OSError, RuntimeError) as error:
        try:
            restore(install, receipt, archive_edited_ini=False)
        except (OSError, RuntimeError) as restore_error:
            raise RuntimeError(f"{error}\n自动恢复未完成：{restore_error}\n收据：{receipt}") from error
        raise RuntimeError(f"{error}\n已恢复部署前文件。") from error
    print(f"已部署 {install.directory}，根 opt.ini 的 compiler = ref。")


def restore(install: SteamInstall, receipt: Path, *, archive_edited_ini=True) -> None:
    install.require_reviewed_build()
    install.require_closed()
    before, deployed = _read_receipt(receipt, install)
    slots = install.slots()
    current = _snapshot(slots)
    sources = {name: receipt.parent / name for name in _DEPLOY_ORDER}
    for name in _RESTORE_ORDER:
        if current[name] not in (before[name], deployed[name]):
            if name != _INI or not archive_edited_ini:
                raise RuntimeError(f"文件与收据中的部署前后都不匹配：{slots[name]}。")
            if current[name] is not None:
                edited = receipt.parent / f"opt.edited-{current[name]}.ini"
                if _digest(edited) is None:
                    _copy_checked(slots[name], edited, current[name])
                _assert_state({_INI: _digest(edited)}, {_INI: current[name]},
                              {_INI: edited}, "配置归档摘要不符")
                print(f"已归档部署后编辑的配置：{edited}")
        if current[name] != before[name] and before[name] is not None:
            if _digest(sources[name]) != before[name]:
                raise RuntimeError(f"恢复备份缺失或摘要不符：{sources[name]}。")
    _apply(install, current, before, sources, _RESTORE_ORDER)
    print(f"已恢复到部署前的文件摘要：{receipt}")


def verify_loaded(install: SteamInstall, receipt: Path) -> None:
    install.require_reviewed_build()
    _, deployed = _read_receipt(receipt, install)
    pids = winmem.process_ids(install.exe)
    if len(pids) != 1:
        raise RuntimeError(f"需要一个正式 Steam 游戏进程；当前 PID {pids}。")
    pid = pids[0]
    modules = winmem.snapshot_modules(pid)
    slots = install.slots()
    expected_modules = {install.exe.name: install.exe}
    expected_modules.update({name: slots[name] for name in (_ACTIVE, _FACTORY, _LLVM)})
    evidence = []
    for name, expected in expected_modules.items():
        matching = [(base, path) for module, base, path in modules
                    if module.casefold() == name.casefold()]
        if not matching:
            raise RuntimeError(f"PID {pid} 未加载 {name}。请等到主菜单再核验。")
        if len(matching) != 1:
            raise RuntimeError(f"PID {pid} 加载了多个 {name}：{matching}。")
        base, path = matching[0]
        if path.resolve() != expected:
            raise RuntimeError(f"PID {pid} 从 {path} 加载 {name}，预期 {expected}。")
        if name != install.exe.name:
            digest = _require_file_sha256(expected)
            if digest != deployed[name]:
                raise RuntimeError(f"{path} 的磁盘 SHA-256 与收据不符：{digest}。")
            evidence.append(f"PID {pid}  0x{base:x}  {path}  SHA-256={digest}")
    if winmem.process_ids(install.exe) != [pid]:
        raise RuntimeError("模块核验期间游戏进程发生变化，请重试。")
    print("\n".join(evidence))


def close_game(install: SteamInstall) -> None:
    pids = winmem.process_ids(install.exe)
    if not pids:
        print("正式 Steam 游戏已关闭。")
        return
    user = ctypes.WinDLL("user32", use_last_error=True)
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.EnumWindows.argtypes = [callback_type, wintypes.LPARAM]
    user.EnumWindows.restype = wintypes.BOOL
    user.IsWindowVisible.argtypes = [wintypes.HWND]
    user.IsWindowVisible.restype = wintypes.BOOL
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.GetWindowThreadProcessId.restype = wintypes.DWORD
    user.PostMessageW.argtypes = [
        wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
    ]
    user.PostMessageW.restype = wintypes.BOOL
    windows = []

    @callback_type
    def visible_game_window(hwnd, _):
        pid = wintypes.DWORD()
        if (user.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                and pid.value in pids and user.IsWindowVisible(hwnd)):
            windows.append((hwnd, pid.value))
        return True

    if not user.EnumWindows(visible_game_window, 0):
        raise ctypes.WinError(ctypes.get_last_error())
    for hwnd, pid in windows:
        owner = wintypes.DWORD()
        user.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value != pid:
            continue
        image = winmem.process_image(pid)
        if image is None or image.resolve() != install.exe:
            continue
        if not user.PostMessageW(hwnd, 0x0010, 0, 0):  # WM_CLOSE
            raise ctypes.WinError(ctypes.get_last_error())
    deadline = time.monotonic() + 20
    while (remaining := winmem.process_ids(install.exe)):
        if not windows or time.monotonic() >= deadline:
            raise RuntimeError(f"游戏仍在运行（PID {remaining}）。请在游戏窗口内退出。")
        time.sleep(0.2)
    print("正式 Steam 游戏已关闭。")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="正式 Steam 游戏编译器部署与加载核验")
    commands = parser.add_subparsers(dest="command", required=True)
    deploy_parser = commands.add_parser("deploy", help="备份并部署普通 hook")
    deploy_parser.add_argument("--backup", type=Path, required=True, help="新的备份目录")
    deploy_parser.add_argument("--hook", type=Path, help="为本工具树构建的普通 hook")
    deploy_parser.add_argument("--llvm", type=Path, help="同一构建的 LLVM-C.dll")
    commands.add_parser("close", help="请求正式 Steam 游戏正常退出并等待进程结束")
    commands.add_parser("configure", help="切换根 opt.ini 的编译配置").add_argument(
        "profile", choices=_CONFIGURATIONS,
    )
    commands.add_parser("start", help="通过 Steam 启动游戏")
    commands.add_parser("restore", help="按部署收据恢复").add_argument("receipt", type=Path)
    commands.add_parser("verify", help="核验实际加载模块").add_argument("receipt", type=Path)
    args = parser.parse_args(argv)
    if os.name != "nt":
        parser.error("正式 Steam 部署入口只支持 Windows。")
    try:
        install = SteamInstall(tc_common.steam_game_dir().resolve(), tc_common.REPO_ROOT)
        with _exclusive_steam_command():
            if args.command == "deploy":
                hook = args.hook or install.root / "simplexc" / "build" / "compile_hook.dll"
                llvm = args.llvm or hook.with_name(_LLVM)
                deploy(install, hook, llvm, args.backup)
            elif args.command == "close":
                close_game(install)
            elif args.command == "configure":
                configure(install, args.profile)
            elif args.command == "start":
                install.require_closed()
                os.startfile(f"steam://rungameid/{tc_common.STEAM_APP_ID}")
                print("已请求 Steam 启动。请等到主菜单再运行 verify。")
            elif args.command == "restore":
                restore(install, args.receipt.resolve())
            else:
                verify_loaded(install, args.receipt.resolve())
    except (OSError, RuntimeError, ValueError) as error:
        print(f"Steam {args.command} 失败：{error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
