"""Locate the game; frequency reads are shared in services.sim_frequency."""
from __future__ import annotations

import time
from collections.abc import Callable

from libs import tc_common, winmem
from services.sim_frequency import (
    BASE_VA as BASE_VA,
    LINK_CYCLE as LINK_CYCLE,
    LINK_SIM_SPEED as LINK_SIM_SPEED,
    LINK_TIME as LINK_TIME,
    OFF_CYCLE as OFF_CYCLE,
    OFF_SIM_SPEED as OFF_SIM_SPEED,
    OFF_TIME as OFF_TIME,
    Snapshot as Snapshot,
    hz_from_cycle as hz_from_cycle,
    read_hz as read_hz,
    read_speed_time as read_speed_time,
    snapshot as snapshot,
)

EXE = tc_common.GAME_EXE_NAME


def find_game() -> tuple[int, int] | None:
    """游戏在跑、且模块基址拿得到时返回 (pid, 基址)；否则 None。只读，不碰游戏。"""
    pid = winmem.find_pid(EXE)
    if not pid:
        return None
    base, _path = winmem.find_module(pid, EXE)
    return (pid, base) if base else None


def wait_for_game(timeout: float | None = None,
                  say: Callable[[str], None] = print) -> tuple[int, int] | None:
    """等游戏出现，返回 (pid, 基址)；`timeout` 秒内没等到返回 None。

    文案由调用方通过 `say` 注入（本层不决定长什么样、上不上色）。超时那条必须写清
    「接下来该做什么」—— 等不到游戏通常是压根没启动，或进程名被 Steam 更新改过。
    """
    deadline = None if timeout is None else time.time() + timeout
    hinted = False
    while True:
        found = find_game()
        if found:
            return found
        if deadline is not None and time.time() >= deadline:
            say(f"等了 {timeout:.0f}s 也没等到 {EXE} —— 先在 Steam 里把游戏启起来；"
                f"若进程名不是 {EXE}（Steam 更新改过），EXE 与全部偏移都要重新取")
            return None
        if not hinted:
            say(f"等 {EXE} 启动 …（只读内存，不影响游戏）")
            hinted = True
        time.sleep(2.0)
