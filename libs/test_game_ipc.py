#!python3
"""`libs.game_ipc` 的离线单测：帧编解码、按 id 匹配、超时/断线/版本/busy。

不启动游戏：对端用 socketpair 扮 agent，畸形帧直接写字节，不依赖真机。
命名管道那两条用例要能在这台机器上建管道才跑（`_pipe_namespace_ok()`）——
受限环境里整个 `\\\\.\\pipe\\` 命名空间可能都不存在，那种环境跳到下一个用例。
"""
from __future__ import annotations

import ctypes
import ctypes.wintypes as wt
import json
import os
import socket
import struct
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

if not __package__:
    # `python libs/test_game_ipc.py` 把 sys.path[0] 设成 libs/，`from libs import …` 就找不到包了。
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from libs import game_ipc, paths

_k32 = ctypes.WinDLL("kernel32", use_last_error=True)
_k32.CreateNamedPipeW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, wt.DWORD, wt.DWORD,
                                  wt.DWORD, wt.DWORD, ctypes.c_void_p]
_k32.CreateNamedPipeW.restype = wt.HANDLE
_k32.ConnectNamedPipe.argtypes = [wt.HANDLE, ctypes.c_void_p]
_k32.ConnectNamedPipe.restype = wt.BOOL
_k32.CloseHandle.argtypes = [wt.HANDLE]
_k32.CloseHandle.restype = wt.BOOL
_k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
_k32.OpenProcess.restype = wt.HANDLE
_k32.GetProcessTimes.argtypes = [wt.HANDLE] + [ctypes.POINTER(wt.FILETIME)] * 4
_k32.GetProcessTimes.restype = wt.BOOL

_INVALID_HANDLE = ctypes.c_void_p(-1).value
_PIPE_ACCESS_DUPLEX = 0x3
_ERROR_PIPE_CONNECTED = 535
_PIPE_BUFFER = 65536

_PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
_TICKS_PER_SEC = 10_000_000
_UNIX_EPOCH_SEC = 11_644_473_600
_ABSENT_PID = 0xFFFFFFFF          # 不可能存在的 PID：用它扮「目标进程不在」


class _SocketRaw:
    """把 socket 适配成 `FrameStream` 要的流（read / write / set_timeout）。"""

    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock

    def read(self, count: int) -> bytes:
        return self.sock.recv(count)

    def write(self, data: bytes) -> None:
        self.sock.sendall(data)

    def set_timeout(self, seconds: float | None) -> None:
        self.sock.settimeout(seconds)

    def close(self) -> None:
        self.sock.close()


class _ScriptedRaw:
    """按脚本往外给字节的流：造截断帧、畸形帧用，不碰 socket。"""

    def __init__(self, *chunks: bytes) -> None:
        self._chunks = list(chunks)
        self._buffered = b""
        self.written = b""

    def read(self, count: int) -> bytes:
        while not self._buffered and self._chunks:
            self._buffered += self._chunks.pop(0)
        if not self._buffered:
            return b""
        out, self._buffered = self._buffered[:count], self._buffered[count:]
        return out

    def write(self, data: bytes) -> None:
        self.written += data


def _header(total: int, version: int, op: int, flags: int, request_id: int) -> bytes:
    return struct.pack("<IBBHI", total, version, op, flags, request_id)


def _frame(op: int, request_id: int, body: object = None, flags: int = 0) -> bytes:
    return game_ipc.encode_frame(op, request_id, body, flags)


class FrameCodecTest(unittest.TestCase):
    """帧布局与帧级校验；每条都只看字节，不需要对端。"""

    def test_layout_is_little_endian_and_total_includes_header(self):
        data = _frame(game_ipc.OPS["ping"], 7, {"pid": 1234}, flags=0x0102)
        total, version, op, flags, request_id = struct.unpack("<IBBHI", data[:12])
        self.assertEqual(total, len(data))
        self.assertEqual(data[:4], struct.pack("<I", len(data)))
        self.assertEqual(version, game_ipc.PROTOCOL_VERSION)
        self.assertEqual(op, game_ipc.OPS["ping"])
        self.assertEqual(flags, 0x0102)
        self.assertEqual(request_id, 7)
        self.assertEqual(json.loads(data[12:]), {"pid": 1234})

    def test_empty_body_costs_only_the_header(self):
        data = _frame(game_ipc.OPS["hello"], 1)
        self.assertEqual(len(data), game_ipc.HEADER_SIZE)
        self.assertIsNone(game_ipc.FrameStream(_ScriptedRaw(data)).recv().body)

    def test_roundtrip_through_stream(self):
        raw = _ScriptedRaw(_frame(game_ipc.OPS["call"], 42,
                                  {"target": "sim_do", "args": [1, 0]}, flags=9))
        frame = game_ipc.FrameStream(raw).recv()
        self.assertEqual((frame.op, frame.flags, frame.request_id),
                         (game_ipc.OPS["call"], 9, 42))
        self.assertEqual(frame.body, {"target": "sim_do", "args": [1, 0]})

    def test_frame_split_across_reads(self):
        data = _frame(game_ipc.OPS["status"], 9, {"a": 1})
        raw = _ScriptedRaw(*[data[i:i + 3] for i in range(0, len(data), 3)])
        frame = game_ipc.FrameStream(raw).recv()
        self.assertEqual((frame.request_id, frame.body), (9, {"a": 1}))

    def test_no_payload_decodes_to_none(self):
        header = _header(12, game_ipc.PROTOCOL_VERSION, 1, 0, 3)
        frame = game_ipc.FrameStream(_ScriptedRaw(header)).recv()
        self.assertIsNone(frame.body)

    def test_encode_rejects_frame_over_max_frame(self):
        with self.assertRaises(game_ipc.IpcFrameTooLarge) as ctx:
            _frame(game_ipc.OPS["capture.read"], 1, {"blob": "x" * game_ipc.MAX_FRAME})
        self.assertEqual(ctx.exception.code, "frame_too_large")

    def test_encode_respects_explicit_max_frame(self):
        with self.assertRaises(game_ipc.IpcFrameTooLarge):
            game_ipc.encode_frame(1, 1, {"a": 1}, max_frame=16)

    def test_receive_rejects_frame_over_max_frame(self):
        header = _header(4096, game_ipc.PROTOCOL_VERSION, 1, 0, 1)
        stream = game_ipc.FrameStream(_ScriptedRaw(header), max_frame=64)
        with self.assertRaises(game_ipc.IpcFrameTooLarge) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "frame_too_large")

    def test_receive_rejects_total_below_header(self):
        header = _header(4, game_ipc.PROTOCOL_VERSION, 1, 0, 1)
        stream = game_ipc.FrameStream(_ScriptedRaw(header))
        with self.assertRaises(game_ipc.IpcFrameError) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "bad_frame")

    def test_version_mismatch_is_protocol_mismatch(self):
        stream = game_ipc.FrameStream(_ScriptedRaw(_header(12, 99, 1, 0, 1)))
        with self.assertRaises(game_ipc.IpcProtocolMismatch) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "protocol_mismatch")

    def test_truncated_payload_is_frame_truncated(self):
        frame = _frame(game_ipc.OPS["status"], 5, {"state": "loaded"})
        stream = game_ipc.FrameStream(_ScriptedRaw(frame[:-4]))
        with self.assertRaises(game_ipc.IpcFrameTruncated) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "frame_truncated")

    def test_truncated_header_is_frame_truncated(self):
        stream = game_ipc.FrameStream(_ScriptedRaw(b"\x20\x00"))
        with self.assertRaises(game_ipc.IpcFrameTruncated) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "frame_truncated")

    def test_clean_close_between_frames_is_disconnected(self):
        stream = game_ipc.FrameStream(_ScriptedRaw())
        with self.assertRaises(game_ipc.IpcDisconnected) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "disconnected")

    def test_payload_must_be_json(self):
        header = _header(15, game_ipc.PROTOCOL_VERSION, 1, 0, 1)
        stream = game_ipc.FrameStream(_ScriptedRaw(header + b"not json"))
        with self.assertRaises(game_ipc.IpcFrameError) as ctx:
            stream.recv()
        self.assertEqual(ctx.exception.code, "bad_frame")


class _Peer:
    """socketpair 另一头的假 agent：同一条流上收发帧。"""

    def __init__(self, sock: socket.socket) -> None:
        self.raw = _SocketRaw(sock)
        self.stream = game_ipc.FrameStream(self.raw)

    def send(self, op: int, request_id: int, body: object = None) -> None:
        self.stream.send(op, request_id, body)

    def recv(self) -> game_ipc.Frame:
        return self.stream.recv()

    def close(self) -> None:
        self.raw.close()


class ClientMatchTest(unittest.TestCase):
    """请求/响应按 request_id 配对，以及超时、断线、未知 op。"""

    def setUp(self):
        ours, theirs = socket.socketpair()
        self.peer = _Peer(theirs)
        self.addCleanup(self.peer.close)
        self.client = game_ipc.Client(game_ipc.FrameStream(_SocketRaw(ours)), timeout=2.0)
        self.addCleanup(self.client.close)

    def _reply(self, *, body_of=None, id_offset: int = 0) -> dict:
        """后台线程收下一条请求并按条件回包；返回能看到那条请求的 dict。"""
        seen: dict = {}

        def serve() -> None:
            request = self.peer.recv()
            seen["request"] = request
            request_id = request.request_id + id_offset
            body = (body_of(request.request_id) if body_of is not None
                    else {"id": request_id, "status": "ok", "payload": {}})
            self.peer.send(request.op, request_id, body)

        thread = threading.Thread(target=serve)
        thread.start()
        self.addCleanup(thread.join, 2.0)
        return seen

    def test_request_ids_increase_and_match(self):
        seen = self._reply()
        first = self.client.request("ping", {})
        self.assertEqual(seen["request"].op, game_ipc.OPS["ping"])
        self.assertEqual(seen["request"].request_id, 1)
        self.assertEqual(first["id"], 1)

        seen = self._reply()
        second = self.client.request("status")
        self.assertEqual(seen["request"].request_id, 2)
        self.assertEqual(second["id"], 2)

    def test_unknown_op_is_value_error(self):
        with self.assertRaises(ValueError):
            self.client.request("hook.explode", {})

    def test_response_with_other_id_is_request_mismatch(self):
        self._reply(id_offset=1)
        with self.assertRaises(game_ipc.IpcRequestMismatch) as ctx:
            self.client.request("ping", {})
        self.assertEqual(ctx.exception.code, "request_mismatch")

    def test_body_id_must_match_too(self):
        self._reply(body_of=lambda req_id: {"id": 99, "status": "ok", "payload": {}})
        with self.assertRaises(game_ipc.IpcRequestMismatch):
            self.client.request("ping", {})

    def test_business_status_is_returned_not_raised(self):
        """`status: failed` 是 agent 的业务结果，transport 不翻译成异常。"""
        self._reply(body_of=lambda req_id: {"id": req_id, "status": "failed",
                                            "error": "pump_missing"})
        body = self.client.request("call", {"target": "sim_do", "args": [1, 0]})
        self.assertEqual(body["error"], "pump_missing")

    def test_timeout_is_its_own_error(self):
        with self.assertRaises(game_ipc.IpcTimeout) as ctx:
            self.client.request("ping", {}, timeout=0.05)
        self.assertEqual(ctx.exception.code, "timeout")

    def test_disconnect_is_not_timeout(self):
        def serve() -> None:
            self.peer.recv()
            self.peer.close()

        thread = threading.Thread(target=serve)
        thread.start()
        self.addCleanup(thread.join, 2.0)
        with self.assertRaises(game_ipc.IpcDisconnected) as ctx:
            self.client.request("ping", {}, timeout=2.0)
        self.assertEqual(ctx.exception.code, "disconnected")

    def test_unknown_target_is_returned_not_raised(self):
        """表外的名字是 agent 的业务回答（`unsupported_target`），transport 原样交给上层。"""
        seen = self._reply(body_of=lambda req_id: {
            "ok": False, "phase": "failed", "error": "unsupported_target"})
        body = self.client.request("call", {"target": "not_a_target", "args": [1, 0]})
        self.assertEqual(seen["request"].body, {"target": "not_a_target", "args": [1, 0]})
        self.assertEqual(body["error"], "unsupported_target")
        self.assertEqual(body["phase"], "failed")

    def test_bad_args_is_returned_not_raised(self):
        """参数个数不符（这里 `args` 只给了一个）也是 agent 的业务回答，不是帧错误。"""
        seen = self._reply(body_of=lambda req_id: {
            "ok": False, "phase": "failed", "error": "bad_args"})
        body = self.client.request("call", {"target": "sim_do", "args": [1]})
        self.assertEqual(seen["request"].body, {"target": "sim_do", "args": [1]})
        self.assertEqual(body["error"], "bad_args")


class ErrorCodeTest(unittest.TestCase):
    def test_codes_are_distinct(self):
        codes = [game_ipc.IpcNotStarted.code, game_ipc.IpcBusy.code,
                 game_ipc.IpcTimeout.code, game_ipc.IpcDisconnected.code,
                 game_ipc.IpcProtocolMismatch.code, game_ipc.IpcFrameTruncated.code,
                 game_ipc.IpcFrameTooLarge.code, game_ipc.IpcRequestMismatch.code]
        self.assertEqual(len(set(codes)), len(codes))

    def test_expected_codes_are_stable(self):
        self.assertEqual(game_ipc.IpcNotStarted.code, "not_started")
        self.assertEqual(game_ipc.IpcBusy.code, "busy")
        self.assertEqual(game_ipc.IpcTimeout.code, "timeout")
        self.assertEqual(game_ipc.IpcDisconnected.code, "disconnected")
        self.assertEqual(game_ipc.IpcProtocolMismatch.code, "protocol_mismatch")

    def test_frame_errors_share_a_base(self):
        for cls in (game_ipc.IpcFrameTooLarge, game_ipc.IpcFrameTruncated,
                    game_ipc.IpcRequestMismatch):
            self.assertTrue(issubclass(cls, game_ipc.IpcFrameError))
        for cls in (game_ipc.IpcNotStarted, game_ipc.IpcBusy, game_ipc.IpcTimeout,
                    game_ipc.IpcDisconnected, game_ipc.IpcProtocolMismatch,
                    game_ipc.IpcFrameError):
            self.assertTrue(issubclass(cls, game_ipc.IpcError))


class DiscoveryTest(unittest.TestCase):
    """发现路径只从 `paths.agent_pipe_file()` 拿；容器假的 tmp 走。"""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.tmp = Path(temp.name)
        patcher = mock.patch.object(paths, "TMP", self.tmp)
        patcher.start()
        self.addCleanup(patcher.stop)

    def test_path_is_pid_and_start_time(self):
        self.assertEqual(paths.agent_pipe_file(1234, 987),
                         self.tmp / "agent" / "1234_987" / "agent.pipe")

    def test_missing_file_is_not_started(self):
        with self.assertRaises(game_ipc.IpcNotStarted) as ctx:
            game_ipc.read_pipe_name(1234, 987)
        self.assertEqual(ctx.exception.code, "not_started")

    def test_empty_file_is_not_started(self):
        path = paths.agent_pipe_file(1234, 987)
        path.parent.mkdir(parents=True)
        path.write_text("  \n", encoding="utf-8")
        with self.assertRaises(game_ipc.IpcNotStarted):
            game_ipc.read_pipe_name(1234, 987)

    def test_name_is_stripped(self):
        path = paths.agent_pipe_file(1234, 987)
        path.parent.mkdir(parents=True)
        path.write_text("Local\\tc_agent_1_2\n", encoding="utf-8")
        self.assertEqual(game_ipc.read_pipe_name(1234, 987), "Local\\tc_agent_1_2")

    def test_pipe_path_prefixes_only_bare_names(self):
        self.assertEqual(game_ipc.pipe_path("Local\\a"), "\\\\.\\pipe\\Local\\a")
        self.assertEqual(game_ipc.pipe_path("\\\\.\\pipe\\Local\\a"), "\\\\.\\pipe\\Local\\a")

    def test_absent_pipe_is_not_started_not_busy(self):
        name = f"Local\\tc_game_ipc_absent_{os.getpid()}"
        with self.assertRaises(game_ipc.IpcNotStarted) as ctx:
            game_ipc.open_pipe(name, timeout=0.2)
        self.assertEqual(ctx.exception.code, "not_started")


def _own_start_time() -> int:
    """本进程的创建时间（Unix 秒）—— 与 loader 写 `tmp/agent/<pid>_<starttime>/` 同一个量。

    故意不调 `game_ipc.process_start_time`：这是「进程真在」那个样本自己算的，
    两边同时错才不会互相遮掩。
    """
    handle = _k32.OpenProcess(_PROCESS_QUERY_LIMITED_INFORMATION, False, os.getpid())
    if not handle:
        raise AssertionError("OpenProcess(自己) 失败")
    created, exited, kernel, user = (wt.FILETIME() for _ in range(4))
    try:
        ok = _k32.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited),
                                  ctypes.byref(kernel), ctypes.byref(user))
    finally:
        _k32.CloseHandle(handle)
    if not ok:
        raise AssertionError("GetProcessTimes(自己) 失败")
    ticks = (created.dwHighDateTime << 32) | created.dwLowDateTime
    return ticks // _TICKS_PER_SEC - _UNIX_EPOCH_SEC


class AbsentStateTest(unittest.TestCase):
    """`classify_absent` 的三种「连不上」：三者处置不同，不能只靠一句消息。"""

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        patcher = mock.patch.object(paths, "TMP", Path(temp.name))
        patcher.start()
        self.addCleanup(patcher.stop)

    def _pipe_file(self, pid: int, start_time: int, text: str = "Local\\tc_absent") -> None:
        path = paths.agent_pipe_file(pid, start_time)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def test_process_missing(self):
        absent = game_ipc.classify_absent(_ABSENT_PID, 1759000000)
        self.assertEqual(absent.reason, game_ipc.PROCESS_MISSING)
        self.assertEqual((absent.pid, absent.start_time), (_ABSENT_PID, 1759000000))

    def test_reused_pid_is_process_missing(self):
        """PID 在、但不是那次启动：与「进程不在」同一种（目录名里的 start_time 才是身份）。"""
        absent = game_ipc.classify_absent(os.getpid(), _own_start_time() - 1)
        self.assertEqual(absent.reason, game_ipc.PROCESS_MISSING)

    def test_pipe_file_missing(self):
        """进程在跑、目录也在，但 loader 没写完 `agent.pipe`：再等等，不是重载。"""
        absent = game_ipc.classify_absent(os.getpid(), _own_start_time())
        self.assertEqual(absent.reason, game_ipc.PIPE_FILE_MISSING)

    def test_agent_gone_when_pipe_file_outlives_process(self):
        """`agent.pipe` 在、写它的进程已经退出：上一次加载的残留，要重载。"""
        self._pipe_file(_ABSENT_PID, 1759000000)
        absent = game_ipc.classify_absent(_ABSENT_PID, 1759000000)
        self.assertEqual(absent.reason, game_ipc.AGENT_GONE)

    def test_live_process_with_pipe_file_has_no_absent(self):
        pid, start_time = os.getpid(), _own_start_time()
        self._pipe_file(pid, start_time)
        self.assertIsNone(game_ipc.classify_absent(pid, start_time))

    def test_not_started_carries_the_reason(self):
        with self.assertRaises(game_ipc.IpcNotStarted) as ctx:
            game_ipc.read_pipe_name(_ABSENT_PID, 1759000000)
        self.assertEqual(ctx.exception.absent.reason, game_ipc.PROCESS_MISSING)

    def test_empty_pipe_file_of_live_process_is_pipe_file_missing(self):
        pid, start_time = os.getpid(), _own_start_time()
        self._pipe_file(pid, start_time, "  \n")
        with self.assertRaises(game_ipc.IpcNotStarted) as ctx:
            game_ipc.read_pipe_name(pid, start_time)
        self.assertEqual(ctx.exception.absent.reason, game_ipc.PIPE_FILE_MISSING)

    def test_reasons_are_distinct(self):
        reasons = [game_ipc.PROCESS_MISSING, game_ipc.PIPE_FILE_MISSING, game_ipc.AGENT_GONE]
        self.assertEqual(len(set(reasons)), len(reasons))


def _create_pipe(name: str, instances: int) -> int | None:
    """建一个双工管道实例（测试扮 agent 侧）；建不了返回 None。"""
    handle = _k32.CreateNamedPipeW(game_ipc.pipe_path(name), _PIPE_ACCESS_DUPLEX, 0,
                                   instances, _PIPE_BUFFER, _PIPE_BUFFER, 0, None)
    if not handle or handle == _INVALID_HANDLE:
        return None
    return handle


def _pipe_namespace_ok() -> bool:
    """这台机器能不能建命名管道；不能就整类跳过（沙箱里连 `\\\\.\\pipe\\` 都没有）。"""
    handle = _create_pipe(f"Local\\tc_game_ipc_probe_{os.getpid()}", 1)
    if handle is None:
        return False
    _k32.CloseHandle(handle)
    return True


def _accept(handle: int) -> bool:
    """服务端接上客户端；客户端先连上时 `ConnectNamedPipe` 报 ERROR_PIPE_CONNECTED 也算接上。"""
    if _k32.ConnectNamedPipe(handle, None):
        return True
    return ctypes.get_last_error() == _ERROR_PIPE_CONNECTED


class NamedPipeTransportTest(unittest.TestCase):
    """真命名管道上的闭环：发现文件 → 连接 → 一问一答；第二个客户端 busy。"""

    def setUp(self):
        if not _pipe_namespace_ok():
            self.skipTest("这台机器建不了命名管道，跳过真管道用例")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        patcher = mock.patch.object(paths, "TMP", Path(temp.name))
        patcher.start()
        self.addCleanup(patcher.stop)
        self.pid = 4242
        self.start_time = 1759000000
        self.name = f"Local\\tc_game_ipc_{os.getpid()}_{id(self)}"
        pipe_file = paths.agent_pipe_file(self.pid, self.start_time)
        pipe_file.parent.mkdir(parents=True, exist_ok=True)
        pipe_file.write_text(self.name, encoding="utf-8")

    def _server(self, instances: int = 1) -> game_ipc.PipeStream:
        handle = _create_pipe(self.name, instances)
        if handle is None:
            self.skipTest("建不了管道实例")
        stream = game_ipc.PipeStream(handle)
        self.addCleanup(stream.close)   # 句柄随用例结束关掉，不留残留管道
        return stream

    def test_request_response_through_discovery(self):
        server = self._server()
        seen: dict = {}

        def serve() -> None:
            if not _accept(server.handle):
                return
            stream = game_ipc.FrameStream(server)
            request = stream.recv()
            seen["request"] = request
            stream.send(request.op, request.request_id,
                        {"id": request.request_id, "status": "ok",
                         "payload": {"pid": 1234, "agent": "test"}})

        thread = threading.Thread(target=serve)
        thread.start()
        self.addCleanup(thread.join, 5.0)
        with game_ipc.Client.connect(self.pid, self.start_time, timeout=5.0) as client:
            body = client.request("ping", {})
        self.assertEqual(seen["request"].op, game_ipc.OPS["ping"])
        self.assertEqual(body["payload"]["agent"], "test")

    def test_timeout_waiting_for_reply(self):
        server = self._server()
        seen: dict = {}

        def serve() -> None:
            if not _accept(server.handle):
                return
            stream = game_ipc.FrameStream(server)
            seen["request"] = stream.recv()   # 收下但故意不回

        thread = threading.Thread(target=serve)
        thread.start()
        self.addCleanup(thread.join, 5.0)
        client = game_ipc.Client.connect(self.pid, self.start_time, timeout=0.2)
        self.addCleanup(client.close)
        started = time.monotonic()
        with self.assertRaises(game_ipc.IpcTimeout) as ctx:
            client.request("ping", {})
        self.assertEqual(ctx.exception.code, "timeout")
        self.assertLess(time.monotonic() - started, 2.0)
        self.assertEqual(seen["request"].op, game_ipc.OPS["ping"])

    def test_server_close_after_reply_is_disconnected(self):
        server = self._server()

        def serve() -> None:
            if not _accept(server.handle):
                return
            stream = game_ipc.FrameStream(server)
            request = stream.recv()
            stream.send(request.op, request.request_id,
                        {"id": request.request_id, "status": "ok"})
            server.close()

        thread = threading.Thread(target=serve)
        thread.start()
        self.addCleanup(thread.join, 5.0)
        client = game_ipc.Client.connect(self.pid, self.start_time, timeout=2.0)
        self.addCleanup(client.close)
        self.assertEqual(client.request("ping", {})["status"], "ok")
        with self.assertRaises(game_ipc.IpcDisconnected) as ctx:
            client.request("ping", {})
        self.assertEqual(ctx.exception.code, "disconnected")

    def test_second_client_is_busy(self):
        self._server()
        first = game_ipc.Client.connect(self.pid, self.start_time, timeout=1.0,
                                        connect_timeout=1.0)
        self.addCleanup(first.close)
        with self.assertRaises(game_ipc.IpcBusy) as ctx:
            game_ipc.Client.connect(self.pid, self.start_time, connect_timeout=0.2)
        self.assertEqual(ctx.exception.code, "busy")

    def test_reconnect_after_agent_restart(self):
        """agent 重载（旧管道实例没了、发现文件不变）后能重新连上，request_id 从头数。"""
        def ask(server: game_ipc.PipeStream, seen: dict, tag: str) -> None:
            if not _accept(server.handle):
                return
            stream = game_ipc.FrameStream(server)
            request = stream.recv()
            seen[tag] = request.request_id
            stream.send(request.op, request.request_id,
                        {"id": request.request_id, "status": "ok", "payload": {"tag": tag}})

        first, seen = self._server(), {}
        thread = threading.Thread(target=ask, args=(first, seen, "first"))
        thread.start()
        self.addCleanup(thread.join, 5.0)
        with game_ipc.Client.connect(self.pid, self.start_time, timeout=5.0) as client:
            self.assertEqual(client.request("ping", {})["payload"]["tag"], "first")
        first.close()   # 上一趟 agent 的管道实例消失：端口没了，发现文件还在

        second = self._server()
        thread = threading.Thread(target=ask, args=(second, seen, "second"))
        thread.start()
        self.addCleanup(thread.join, 5.0)
        with game_ipc.Client.connect(self.pid, self.start_time, timeout=5.0) as client:
            self.assertEqual(client.request("ping", {})["payload"]["tag"], "second")
        self.assertEqual(seen, {"first": 1, "second": 1})


if __name__ == "__main__":
    unittest.main()
