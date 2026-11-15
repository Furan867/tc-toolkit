#!python3
"""agent 命名管道上的 transport：帧编解码、按请求 id 匹配、超时、错误码。

设计见 `docs/specs/2026-11-08-game-hook-control-infrastructure.md` §7-§8、§11。本模块
**只做 transport**：不认识游戏函数名、`phase`、target 表、拓扑。响应体里的业务错误码
（`pump_missing` / `unknown_target` …）原样交给上层，不翻译成异常 —— 一翻译，
「连不上 agent」和「连上了但那次调用失败」就混成同一种，调用方没法分别处理。

`status` 的 `points[]` 是唯一例外：它的字段模型（`PointStatus`）在这里，因为那些字段名
是跨语言契约，只能有一处拼写。

帧（小端，`total_len` 含 12 字节头，payload 是 UTF-8 JSON）：

    [4B total_len][1B version][1B op][2B flags][4B request_id][payload]

`version` 不等于 `PROTOCOL_VERSION` 报 `IpcProtocolMismatch`，**不当**「连不上」：
管道通了、agent 也装上了，只是版本不同 —— 这两种情况要分别告诉人（§7 hello 帧的同一判据）。

`op` 只有 1 字节，所以 名字 ↔ 码 的对照表在 `OPS`。这是与 C 侧 agent 的跨语言契约，
改一处必须改另一处（同 `libs/hook_log.py` 的格式契约）。

管道发现只有一处：loader 把管道名写进 `libs.paths.agent_pipe_file(pid, start_time)`
（`tmp/agent/<pid>_<starttime>/agent.pipe`），本模块只读那一处，不自己拼路径。
"""
from __future__ import annotations

import contextlib
import ctypes
import ctypes.wintypes as wt
import json
import struct
import threading
import time
from dataclasses import dataclass

# `import libs.x as x` 而不是 `from libs import x`：pi-lens 只按 `libs/__init__.py` 里
# 有没有这个名字判子模块，后者会被报成「未知符号」。
import libs.paths as paths

PROTOCOL_VERSION = 3   # 与 native/facility/control/ipc.hh 的 IPC_VERSION 同值：改一处必须改另一处
MAX_FRAME = 64 * 1024
MAX_REQUEST_ID = 0xFFFFFFFF
DEFAULT_TIMEOUT = 30.0
DEFAULT_CONNECT_TIMEOUT = 5.0

HEADER = struct.Struct("<IBBHI")
HEADER_SIZE = HEADER.size

# 协议 v3 的 op（§7/§11）。码值由 C 侧 agent 决定并与这里逐条一致。
# 10 是 v3 移除的 `agent.stop`（全局停止不存在了），留空不复用 —— 复用会让「新客户端对旧
# agent」这一对错位一个码，而不是在帧头版本上就断开。
OPS = {
    "hello": 1,
    "ping": 2,
    "status": 3,
    "points.enable": 4,
    "points.disable": 5,
    "capture.read": 6,
    "call": 7,
    "call.poll": 8,
    "call.cancel": 9,
    "products": 11,
    "product.disable": 12,
    "product.enable": 13,
    "capture.flush": 14,
}

# 点的 owner（v3）：产品索引从 0 起，负数两个是哨兵。与 native/facility/attach/dispatch.hh 的
# `TC_OWNER_*` 同值 —— 改一处必须改另一处。
OWNER_FACILITY = -1   # 设施自己持有（例如 frame.tick）
OWNER_NONE = -2       # 还没绑到任何产品

# 产品的 `needs` 位掩码，与 native/facility/include/facility.h 的 `TC_NEED_*` 同值。
NEEDS = {
    "capture": 1 << 0,
    "frame": 1 << 1,
    "ipc": 1 << 2,
}


@dataclass(frozen=True)
class PointStatus:
    """`status` 的 `points[]` 一项。

    v3 把「谁在用这个点」变成字段而不是让调用方自己猜：`owner` 是产品索引，或
    `OWNER_FACILITY` / `OWNER_NONE`。`active` 是**那个 owner 的**启用位，不是点自己的 ——
    所以「装上了但 owner 停了」与「根本没装」现在分得开。无默认值：旧形状里没有 owner，
    给它一个占位值就等于把「设施自己」和「没绑」合成同一种。
    """

    alias: str
    module: str
    kind: str
    cap: str
    installed: bool
    active: bool
    hits: int
    rva: int
    owner: int

    @classmethod
    def from_json(cls, raw: object) -> PointStatus:
        """一行 JSON 对象 → 这里。缺字段/类型不对是协议不符，`ValueError` 带上原样的行。"""
        if not isinstance(raw, dict):
            raise ValueError(f"points[] 的一项不是 JSON 对象：{raw!r}")
        try:
            return cls(alias=str(raw["alias"]), module=str(raw["module"]),
                       kind=str(raw["kind"]), cap=str(raw["cap"]),
                       installed=raw["installed"], active=raw["active"],
                       hits=int(raw["hits"]), rva=int(raw["rva"]),
                       owner=int(raw["owner"]))
        except (KeyError, TypeError, ValueError) as exc:
            raise ValueError(f"points[] 的一项不合 v3（{exc}）：{raw!r}") from exc

k32 = ctypes.WinDLL("kernel32", use_last_error=True)

_INVALID_HANDLE = ctypes.c_void_p(-1).value
GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
# 只做身份识别、不要模拟（§7）：服务端拿不到调用方身份就不能冒用它。
_SECURITY_SQOS_PRESENT = 0x00100000
_SECURITY_IDENTIFICATION = 0x00010000
_CLIENT_FLAGS = _SECURITY_SQOS_PRESENT | _SECURITY_IDENTIFICATION

ERROR_FILE_NOT_FOUND = 2
ERROR_PATH_NOT_FOUND = 3
ERROR_ACCESS_DENIED = 5
ERROR_BROKEN_PIPE = 109
ERROR_PIPE_BUSY = 231
_NMPWAIT_WAIT_FOREVER = 0xFFFFFFFF
_POLL_INTERVAL = 0.002   # 管道读超时靠 Peek 轮询；2 ms 与主频采样的节拍同量级

_PIPE_PREFIX = "\\\\.\\pipe\\"

k32.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, ctypes.c_void_p,
                            wt.DWORD, wt.DWORD, wt.HANDLE]
k32.CreateFileW.restype = wt.HANDLE
k32.WaitNamedPipeW.argtypes = [wt.LPCWSTR, wt.DWORD]
k32.WaitNamedPipeW.restype = wt.BOOL
k32.ReadFile.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD,
                         ctypes.POINTER(wt.DWORD), ctypes.c_void_p]
k32.ReadFile.restype = wt.BOOL
k32.WriteFile.argtypes = [wt.HANDLE, ctypes.c_char_p, wt.DWORD,
                          ctypes.POINTER(wt.DWORD), ctypes.c_void_p]
k32.WriteFile.restype = wt.BOOL
k32.PeekNamedPipe.argtypes = [wt.HANDLE, ctypes.c_void_p, wt.DWORD,
                              ctypes.POINTER(wt.DWORD), ctypes.POINTER(wt.DWORD),
                              ctypes.POINTER(wt.DWORD)]
k32.PeekNamedPipe.restype = wt.BOOL
k32.CloseHandle.argtypes = [wt.HANDLE]
k32.CloseHandle.restype = wt.BOOL
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.OpenProcess.restype = wt.HANDLE
k32.GetProcessTimes.argtypes = [wt.HANDLE] + [ctypes.POINTER(wt.FILETIME)] * 4
k32.GetProcessTimes.restype = wt.BOOL

_PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
_TICKS_PER_SEC = 10_000_000            # FILETIME 的 100 ns 单位
_UNIX_EPOCH_SEC = 11_644_473_600       # 1601-01-01 → 1970-01-01 的秒数

# 「连不上」的三分（`classify_absent`）。三者的处置不同：等游戏起来 / 等 loader 跑完 /
# 重载 agent —— 所以是一个字段，不是消息里的措辞。
PROCESS_MISSING = "process_missing"    # 目标进程不在（或 PID 已被另一次启动复用）
PIPE_FILE_MISSING = "pipe_file_missing"  # 进程在跑，但 loader 还没写 agent.pipe
AGENT_GONE = "agent_gone"              # agent.pipe 在，但写它的那个进程已经退出


@dataclass(frozen=True)
class Absent:
    """客户端侧「连不上」的诊断：`reason` 是判据（上面三个常量），其余是给人对目录用的。"""

    reason: str
    pid: int
    start_time: int

    @property
    def message(self) -> str:
        if self.reason == PROCESS_MISSING:
            return f"pid {self.pid} 不在（或已不是 {self.start_time} 那次启动）"
        if self.reason == PIPE_FILE_MISSING:
            return f"pid {self.pid} 在跑，但 loader 还没写 agent.pipe"
        return f"agent.pipe 在，但 pid {self.pid} 已经退出（上一次加载的残留）"


class IpcError(Exception):
    """transport 错误的基类。`code` 是稳定判据，消息只给人看（措辞会变）。"""

    code = "error"


class IpcNotStarted(IpcError):
    """没发现管道。`absent` 说清是哪一种（`classify_absent` 的结论，可能为 None）。"""

    code = "not_started"

    def __init__(self, message: str, absent: Absent | None = None) -> None:
        super().__init__(message)
        self.absent = absent


class IpcBusy(IpcError):
    """管道被另一个客户端占着（第一版单 owner，§7）。"""

    code = "busy"


class IpcTimeout(IpcError):
    """等对端数据超时。区别于断线：管道还在，只是没回话。"""

    code = "timeout"


class IpcDisconnected(IpcError):
    """对端关了管道 / 往断掉的管道上写。"""

    code = "disconnected"


class IpcProtocolMismatch(IpcError):
    """帧版本不是本端说的那一版：agent 装上了，但协议对不上。"""

    code = "protocol_mismatch"


class IpcFrameError(IpcError):
    """帧本身坏了：长度不合、截断、id 不匹配。"""

    code = "bad_frame"


class IpcFrameTooLarge(IpcFrameError):
    code = "frame_too_large"


class IpcFrameTruncated(IpcFrameError):
    code = "frame_truncated"


class IpcRequestMismatch(IpcFrameError):
    code = "request_mismatch"


@dataclass(frozen=True)
class Frame:
    """一帧解出来的东西。`body` 是 payload 的 JSON 解码结果，transport 不看内容。"""

    op: int
    flags: int
    request_id: int
    body: object


def encode_frame(op: int, request_id: int, body: object = None, flags: int = 0, *,
                 max_frame: int = MAX_FRAME) -> bytes:
    """组一帧。`body` 为 `None` 时 payload 为空（不写字符串 `null`）。"""
    payload = b"" if body is None else json.dumps(
        body, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    total = HEADER_SIZE + len(payload)
    if total > max_frame:
        raise IpcFrameTooLarge(f"帧 {total} 字节，超过上限 {max_frame}")
    return HEADER.pack(total, PROTOCOL_VERSION, op, flags, request_id) + payload


class FrameStream:
    """帧的收发，作用在任意字节流上 —— 编解码只在这里。

    流只要两个方法：`read(n) -> bytes`（可以少给，EOF 返回 `b""`）与 `write(data)`
    （写全部）。可选 `set_timeout(seconds)`：有它才支持 `Client.request(timeout=)`；
    读超时必须抛 `TimeoutError`（socket 与 `PipeStream` 都归到它）。
    """

    def __init__(self, raw, *, max_frame: int = MAX_FRAME) -> None:
        self.raw = raw
        self.max_frame = max_frame

    def set_timeout(self, seconds: float | None) -> None:
        setter = getattr(self.raw, "set_timeout", None)
        if setter is None:
            raise NotImplementedError("这个流没有 set_timeout，设不了超时")
        setter(seconds)

    def send(self, op: int, request_id: int, body: object = None, flags: int = 0) -> None:
        data = encode_frame(op, request_id, body, flags, max_frame=self.max_frame)
        try:
            self.raw.write(data)
        except TimeoutError as exc:
            raise IpcTimeout("写请求超时") from exc
        except OSError as exc:
            raise IpcDisconnected(f"写请求失败：{exc}") from exc

    def recv(self) -> Frame:
        total, version, op, flags, request_id = HEADER.unpack(
            self._read_exact(HEADER_SIZE, frame_start=True))
        if version != PROTOCOL_VERSION:
            raise IpcProtocolMismatch(f"帧版本 {version}，本端只说 {PROTOCOL_VERSION}")
        if total < HEADER_SIZE:
            raise IpcFrameError(f"total_len={total} 小于 {HEADER_SIZE} 字节的帧头")
        if total > self.max_frame:
            raise IpcFrameTooLarge(f"帧 {total} 字节，超过上限 {self.max_frame}")
        payload = self._read_exact(total - HEADER_SIZE, frame_start=False)
        return Frame(op=op, flags=flags, request_id=request_id, body=_decode_payload(payload))

    def close(self) -> None:
        closer = getattr(self.raw, "close", None)
        if closer is not None:
            with contextlib.suppress(OSError):
                closer()   # 关一个已经断掉的管道不该再抛

    def _read_exact(self, count: int, *, frame_start: bool) -> bytes:
        """收满 `count` 字节。

        一个字节都没收到：在帧边界上是对端正常关闭（`IpcDisconnected`），在 payload
        中间是帧被截断（`IpcFrameTruncated`）—— 两者的处置不同，不能合成一种。
        """
        chunks: list[bytes] = []
        got = 0
        while got < count:
            try:
                chunk = self.raw.read(count - got)
            except TimeoutError as exc:
                raise IpcTimeout("等响应超时") from exc
            except OSError as exc:
                raise IpcDisconnected(f"读响应失败：{exc}") from exc
            if not chunk:
                if frame_start and got == 0:
                    raise IpcDisconnected("对端关闭了管道")
                raise IpcFrameTruncated(f"帧收到一半就断了：{got}/{count} 字节")
            chunks.append(chunk)
            got += len(chunk)
        return b"".join(chunks)


def _decode_payload(payload: bytes) -> object:
    if not payload:
        return None
    try:
        return json.loads(payload)
    except json.JSONDecodeError as exc:
        raise IpcFrameError(f"payload 不是 JSON：{exc}") from exc


def _win_error(call: str) -> OSError:
    """Win32 失败 → `OSError`；`FrameStream` 把它归成断线。"""
    err = ctypes.get_last_error()
    return OSError(err, f"{call} 失败：{ctypes.FormatError(err).strip()}")


def pipe_path(name: str) -> str:
    """把发现文件里的管道名补成 `CreateFileW` 要的路径；已经是全路径就原样用。

    名字里的 `Local\\` 命名空间归 loader 管：本函数不替它补 —— 补错的后果是连到
    别的会话的管道上，宁可连不上。
    """
    if name.lower().startswith(_PIPE_PREFIX):
        return name
    return _PIPE_PREFIX + name


class PipeStream:
    """一个已连上的命名管道句柄上的字节流（客户端与服务端两侧同一个实现）。

    句柄是同步的，`ReadFile` 会一直阻塞，所以超时靠 `PeekNamedPipe` 轮询实现 ——
    同步句柄上等不到「可读」信号，只有 overlapped 才等得到；§7 要求服务端用
    overlapped，客户端这一侧是一次一条请求，没必要。
    """

    def __init__(self, handle: int) -> None:
        self.handle: int | None = handle
        self._deadline: float | None = None

    def set_timeout(self, seconds: float | None) -> None:
        self._deadline = None if seconds is None else time.monotonic() + seconds

    def read(self, count: int) -> bytes:
        if not self._wait_readable():
            return b""   # 对端关了管道，上层按断线处理
        buf = ctypes.create_string_buffer(max(count, 1))
        got = wt.DWORD(0)
        if not k32.ReadFile(self.handle, buf, count, ctypes.byref(got), None):
            raise _win_error("ReadFile")
        return buf.raw[:got.value]

    def write(self, data: bytes) -> None:
        offset = 0
        while offset < len(data):
            chunk = data[offset:]
            written = wt.DWORD(0)
            if not k32.WriteFile(self.handle, chunk, len(chunk),
                                 ctypes.byref(written), None):
                raise _win_error("WriteFile")
            if written.value == 0:
                raise OSError(ERROR_BROKEN_PIPE, "WriteFile 写了 0 字节")
            offset += written.value

    def close(self) -> None:
        if self.handle:
            k32.CloseHandle(self.handle)
            self.handle = None

    def _wait_readable(self) -> bool:
        avail = wt.DWORD(0)
        while True:
            if not k32.PeekNamedPipe(self.handle, None, 0, None,
                                     ctypes.byref(avail), None):
                if ctypes.get_last_error() == ERROR_BROKEN_PIPE:
                    return False
                raise _win_error("PeekNamedPipe")
            if avail.value:
                return True
            if self._deadline is not None and time.monotonic() >= self._deadline:
                raise TimeoutError("等管道数据超时")
            time.sleep(_POLL_INTERVAL)


def open_pipe(name: str, *, timeout: float | None = DEFAULT_CONNECT_TIMEOUT) -> PipeStream:
    """连到 agent 的命名管道，返回可收发的流。

    `busy` 与「没有这个管道」分开报：前者是另一个客户端占着（§7 第一版单 owner），
    后者是 agent 没加载 —— 两种情况在 `status` 里的含义完全不同（§9）。
    """
    path = pipe_path(name)
    deadline = None if timeout is None else time.monotonic() + timeout
    while True:
        handle = k32.CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, None,
                                 OPEN_EXISTING, _CLIENT_FLAGS, None)
        if handle and handle != _INVALID_HANDLE:
            return PipeStream(handle)
        err = ctypes.get_last_error()
        if err in (ERROR_FILE_NOT_FOUND, ERROR_PATH_NOT_FOUND):
            raise IpcNotStarted(f"{path} 不存在：agent 没加载")
        if err == ERROR_ACCESS_DENIED:
            raise IpcError(f"{path} 拒绝访问：不是当前用户/会话的 agent？")
        if err != ERROR_PIPE_BUSY:
            raise IpcError(f"连不上 {path}：{ctypes.FormatError(err).strip()}")
        if not _wait_pipe_instance(path, deadline):
            raise IpcBusy(f"{path} 被另一个客户端占着（第一版单 owner）")


def _wait_pipe_instance(path: str, deadline: float | None) -> bool:
    """等管道腾出一个实例；`False` = 等到超时。

    等的时候端口可能整个消失（agent 退出）——那是「没加载」，不是「忙」，不能报成 busy。
    """
    if deadline is None:
        wait_ms = _NMPWAIT_WAIT_FOREVER
    else:
        remaining_ms = int((deadline - time.monotonic()) * 1000)
        if remaining_ms <= 0:
            return False
        wait_ms = remaining_ms
    if k32.WaitNamedPipeW(path, wait_ms):
        return True
    if ctypes.get_last_error() in (ERROR_FILE_NOT_FOUND, ERROR_PATH_NOT_FOUND):
        raise IpcNotStarted(f"{path} 等的时候没了：agent 退出了")
    return False


def process_start_time(pid: int) -> int | None:
    """`pid` 的创建时间（Unix 秒）；进程不在 = `None`。

    与 loader 写 `tmp/agent/<pid>_<starttime>/` 时用的是同一个量（同一个
    `GetProcessTimes` 换算），所以能直接和目录名里的 start_time 比。
    """
    handle = k32.OpenProcess(_PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        return None
    created, exited, kernel, user = (wt.FILETIME() for _ in range(4))
    try:
        if not k32.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited),
                                   ctypes.byref(kernel), ctypes.byref(user)):
            return None
    finally:
        k32.CloseHandle(handle)
    ticks = (created.dwHighDateTime << 32) | created.dwLowDateTime
    return ticks // _TICKS_PER_SEC - _UNIX_EPOCH_SEC


def classify_absent(pid: int, start_time: int) -> Absent | None:
    """这一趟 agent 为什么连不上；`None` = 面包屑与进程对得上，该试着连。

    先看进程再看发现文件：进程没了而 `agent.pipe` 还在，那是上一次加载的残留
    （`AGENT_GONE`），不是「loader 还没写」—— 两者的处置正好相反（重载 vs 等）。
    """
    path = paths.agent_pipe_file(pid, start_time)
    try:
        written = bool(path.read_text(encoding="utf-8").strip())
    except OSError:
        written = False
    if process_start_time(pid) != start_time:
        return Absent(AGENT_GONE if written else PROCESS_MISSING, pid, start_time)
    if not written:
        return Absent(PIPE_FILE_MISSING, pid, start_time)
    return None


def _not_started(pid: int, start_time: int, where: str) -> IpcNotStarted:
    """按 `classify_absent` 的结论造一个带 `absent` 的 `IpcNotStarted`。

    调用方已经读过发现文件且它是缺的/空的，所以 `classify_absent` 的 `None`
    （「面包屑与进程都对得上」）到这里只可能是 `PIPE_FILE_MISSING`。
    """
    absent = classify_absent(pid, start_time)
    if absent is None:
        absent = Absent(PIPE_FILE_MISSING, pid, start_time)
    return IpcNotStarted(f"{where}：{absent.message}", absent)


def read_pipe_name(pid: int, start_time: int) -> str:
    """loader 写在 `paths.agent_pipe_file()` 里的管道名。

    文件不在 / 是空的 = 那一趟 agent 还没起来（`IpcNotStarted`），不是「管道没了」：
    前者说明 loader 没跑完，后者说明 agent 进程里已经退出 —— `absent.reason` 分得开。
    """
    path = paths.agent_pipe_file(pid, start_time)
    try:
        name = path.read_text(encoding="utf-8").strip()
    except FileNotFoundError as exc:
        raise _not_started(pid, start_time, f"{path} 不存在") from exc
    if not name:
        raise _not_started(pid, start_time, f"{path} 是空的")
    return name


class Client:
    """单 owner 客户端：分配 `request_id`、按 id 匹配响应。

    只保证「响应帧的 id 就是这一条请求的 id」；body 里的 `status` / `phase` /
    业务错误码原样返回，transport 不翻译（§8）。
    """

    def __init__(self, stream: FrameStream, *, timeout: float | None = DEFAULT_TIMEOUT) -> None:
        self.stream = stream
        self.timeout = timeout
        self._next_id = 1
        self._lock = threading.Lock()

    @classmethod
    def connect(cls, pid: int, start_time: int, *, timeout: float | None = DEFAULT_TIMEOUT,
                connect_timeout: float | None = DEFAULT_CONNECT_TIMEOUT) -> Client:
        """按 `(pid, start_time)` 找到这一趟 agent 并连上。"""
        raw = open_pipe(read_pipe_name(pid, start_time), timeout=connect_timeout)
        return cls(FrameStream(raw), timeout=timeout)

    def request(self, op: str, payload: object = None,
                timeout: float | None = None) -> object:
        """发一条请求并等它自己的响应，返回响应 body（通常是 dict）。

        不在 `OPS` 里的 op 是调用方的编程错误（`ValueError`），不算 transport 故障 ——
        别把它混进超时/断线的错误码里。
        """
        code = OPS.get(op)
        if code is None:
            raise ValueError(f"未知 op {op!r}；协议里只有 {sorted(OPS)}")
        with self._lock:
            request_id = self._next_id
            self._next_id = 1 if request_id >= MAX_REQUEST_ID else request_id + 1
            seconds = self.timeout if timeout is None else timeout
            if seconds is not None:
                self.stream.set_timeout(seconds)
            self.stream.send(code, request_id, payload)
            frame = self.stream.recv()
        if frame.request_id != request_id:
            raise IpcRequestMismatch(f"等的是 {request_id}，收到 {frame.request_id}")
        body_id = frame.body.get("id") if isinstance(frame.body, dict) else None
        if body_id is not None and body_id != request_id:
            raise IpcRequestMismatch(f"响应体里的 id {body_id} 不是 {request_id}")
        return frame.body

    def close(self) -> None:
        self.stream.close()

    def __enter__(self) -> Client:
        return self

    def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
        self.close()
