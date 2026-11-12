#!python3
"""在游戏进程内那个 agent 的命名管道上敲命令（设计 §7-§9/§11）。

    py tools/agent_cli.py ping              # 服务端还活着吗
    py tools/agent_cli.py status            # state / 逐 point / capture 水位 / pump
    py tools/agent_cli.py call <alias> --args 1,0x10,3   # 按别名调，实参逐槽给
    py tools/agent_cli.py points.disable sim.do
    py tools/agent_cli.py products          # 产品表：state / active / 点计数 / needs
    py tools/agent_cli.py product-disable simplexc      # 只翻产品级 active 位
    py tools/agent_cli.py capture-read      # 原始捕获的快照（不消费 ring，也不落盘）
    py tools/agent_cli.py capture-flush     # 把 capture 环落盘（整环重写，环不清空）

默认连 `tmp/agent/` 下**启动时间最新**的那一趟（loader 每注入一次建一个
`<pid>_<starttime>/` 子目录）。带上 `--pid` 只在那一个进程的实例里挑最新。

退出码
------
    0  agent 回了 `ok: true`
    1  连上了，但这次请求失败（传输中途出错，或 agent 回 `ok: false`）
    2  没连上：没有可连的 agent / 管道忙 / 拒绝访问 / 发现目录读不了

**不打印 traceback**：agent 不在是最常见的运行状态，不是程序错。区分「没连上」与
「连上了但这次调用失败」的是上面这两个退出码，不是错字文案。
"""
from __future__ import annotations

import argparse
import contextlib
import re
import sys
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast

# Windows 下 stdout 走管道时默认 GBK，中文会变乱码
for _stream in (sys.stdout, sys.stderr):
    with contextlib.suppress(Exception):
        cast(Any, _stream).reconfigure(encoding="utf-8", errors="replace")

_REPO = Path(__file__).resolve().parent.parent   # tc-toolkit/
if str(_REPO) not in sys.path:
    sys.path.insert(0, str(_REPO))

# `import libs.x as x` 而不是仓库里通行的 `from libs import x`：pi-lens 只按
# `libs/__init__.py` 里有没有这个名字判子模块，后者会被报成「未知符号」。
import libs.game_ipc as game_ipc  # noqa: E402
import libs.paths as paths  # noqa: E402

EXIT_OK = 0
EXIT_REQUEST_FAILED = 1
EXIT_NO_AGENT = 2

# 子命令 → 帧 op（`libs/game_ipc.OPS` 的键）。只映射名字，不复制码值。
OPS = {
    "ping": "ping",
    "status": "status",
    "call": "call",
    "points.enable": "points.enable",
    "points.disable": "points.disable",
    "capture-read": "capture.read",
    "products": "products",
    "product-disable": "product.disable",
    "product-enable": "product.enable",
    "capture-flush": "capture.flush",
}

_INSTANCE_NAME = re.compile(r"^(\d+)_(\d+)$")


class CliError(RuntimeError):
    """跑不起来（读不了发现目录），不是「agent 不在」。"""


@dataclass(frozen=True)
class AgentInstance:
    """一趟 agent 加载：`(pid, start_time)` 唯一确定它（同 `libs/paths.py` 的目录名）。"""

    pid: int
    start_time: int


def latest_instance(pid: int | None) -> AgentInstance | None:
    """扫 `tmp/agent/<pid>_<starttime>/agent.pipe`，取启动时间最新的一趟。

    目录名里只有带 `agent.pipe` 的那些才算 —— 目录可能是上一次加载留下的空壳
    （loader 建了目录、agent 没起来），连它只会得到「管道不存在」。
    """
    root = paths.agent_root()
    try:
        children = list(root.iterdir())
    except FileNotFoundError:
        return None
    except OSError as exc:
        raise CliError(f"{root} 读不了：{exc}") from exc
    newest: AgentInstance | None = None
    for child in children:
        found = _instance_of(child)
        if found is None:
            continue
        if pid is not None and found.pid != pid:
            continue
        if not paths.agent_pipe_file(found.pid, found.start_time).is_file():
            continue
        if newest is None or found.start_time > newest.start_time:
            newest = found
    return newest


def _instance_of(directory: Path) -> AgentInstance | None:
    """`<pid>_<starttime>` 名字 → 实例；别的名字（残余文件、`.tmp`）不是实例。"""
    matched = _INSTANCE_NAME.match(directory.name)
    if matched is None:
        return None
    return AgentInstance(pid=int(matched.group(1)),
                         start_time=int(matched.group(2)))


def _kv(fields: Sequence[tuple[str, object]]) -> None:
    width = max((len(name) for name, _ in fields), default=0)
    for name, value in fields:
        print(f"{name.ljust(width)}  {value}")


def _flag(value: object) -> str:
    """布尔按协议拼写打印：agent 发的是 JSON `true`/`false`，别印成 Python 的 True。"""
    return "-" if value is None else str(value).lower()


def _capture_line(capture: object) -> str:
    if not isinstance(capture, dict):
        return str(capture)
    return " ".join(f"{key}={capture.get(key, '-')}"
                    for key in ("first_seq", "last_seq", "dropped", "truncated"))


def _pump_line(pump: object) -> str:
    if not isinstance(pump, dict):
        return str(pump)
    return f"ticks={pump.get('ticks', '-')} stalled={_flag(pump.get('stalled'))}"


def print_status(body: dict[str, Any]) -> None:
    """§9 的三层分开列：进程 state、逐点状态、capture 水位与 pump。"""
    _kv([("pid", body.get("pid", "-")),
         ("state", body.get("state", "-")),
         ("protocol_version", body.get("protocol_version", "-")),
         ("agent_sha", body.get("agent_sha") or "-"),
         # 恒为 0：MinGW 产物的 PE TimeDateStamp 就是 0。只印，不当健康信号。
         ("agent_build_time", body.get("agent_build_time", "-")),
         ("build_id", body.get("build_id", "-")),
         ("capture", _capture_line(body.get("capture", "-"))),
         ("pump", _pump_line(body.get("pump", "-")))])
    points = body.get("points") or []
    if not points:
        print("points        （空：点表里一条都没有）")
        return
    print()
    _print_points(points)


def _print_points(points: Sequence[object]) -> None:
    """逐点一行。`owner` 是 v3 的字段：产品索引，或 `facility` / `none` 两个哨兵。"""
    rows = [game_ipc.PointStatus.from_json(point) for point in points]
    alias_width = max(len(row.alias) for row in rows)
    header = (f"{'alias'.ljust(alias_width)}  {'module':<12}  {'cap':<8}  "
              f"{'installed':<9}  {'active':<6}  {'owner':<8}  {'hits':>8}  rva")
    print(header)
    for row in rows:
        print(f"{row.alias.ljust(alias_width)}  "
              f"{row.module:<12}  "
              f"{row.cap:<8}  "
              f"{_flag(row.installed):<9}  "
              f"{_flag(row.active):<6}  "
              f"{_owner_label(row.owner):<8}  "
              f"{row.hits:>8}  {row.rva}")


def _owner_label(owner: int) -> str:
    if owner == game_ipc.OWNER_FACILITY:
        return "facility"
    if owner == game_ipc.OWNER_NONE:
        return "none"
    return str(owner)


def _needs_label(needs: object) -> str:
    """`needs` 是位掩码：印成名字。剩下的位照原值印 —— 它只能来自版本错位，不能悄悄消失。"""
    if not isinstance(needs, int):
        return str(needs)
    names: list[str] = []
    known = 0
    for name, bit in game_ipc.NEEDS.items():
        known |= bit
        if needs & bit:
            names.append(name)
    rest = needs & ~known
    if rest:
        names.append(f"0x{rest:x}")
    return ",".join(names) if names else "-"


def print_products(body: dict[str, Any]) -> None:
    """`products`：一行一个产品。`points_*` 是 claim 的三个计数（owned 里 live 是真装上的）。"""
    products = [row for row in body.get("products") or [] if isinstance(row, dict)]
    if not products:
        print("products      （空：这份构建里没有产品）")
        return
    name_width = max(len(str(row.get("name", ""))) for row in products)
    print(f"{'name'.ljust(name_width)}  {'state':<9}  {'active':<6}  "
          f"{'points_owned':>12}  {'points_live':>11}  {'points_failed':>13}  needs")
    for row in products:
        print(f"{str(row.get('name', '-')).ljust(name_width)}  "
              f"{str(row.get('state', '-')):<9}  "
              f"{_flag(row.get('active')):<6}  "
              f"{str(row.get('points_owned', '-')):>12}  "
              f"{str(row.get('points_live', '-')):>11}  "
              f"{str(row.get('points_failed', '-')):>13}  "
              f"{_needs_label(row.get('needs'))}")


def print_capture(body: dict[str, Any]) -> None:
    records = [record for record in body.get("records") or []
               if isinstance(record, dict)]
    _kv([(key, body.get(key, "-"))
         for key in ("first_seq", "last_seq", "dropped", "truncated")]
        + [("records", len(records))])
    if not records:
        return
    print()
    print(f"{'seq':>6}  {'tid':>7}  {'qpc':>16}  target_index")
    for record in records:
        print(f"{str(record.get('seq', '-')):>6}  "
              f"{str(record.get('tid', '-')):>7}  "
              f"{str(record.get('qpc', '-')):>16}  "
              f"{record.get('target_index', '-')}")


def print_body(body: dict[str, Any]) -> None:
    """ping / call 的响应：字段名就是协议，按 agent 给的顺序原样列。"""
    _kv([(str(name), value) for name, value in body.items()])


def _print_body(command: str, body: object) -> int:
    """按子命令选输出形态。

    退出码先定、与打印成不成功无关：协议里 `ok` 只有 true/false，不是 true 就是
    这次请求失败（连上但出错），对应 EXIT_REQUEST_FAILED。
    """
    if isinstance(body, dict) and body.get("ok") is True:
        if command == "status":
            print_status(body)
        elif command == "capture-read":
            print_capture(body)
        elif command == "products":
            print_products(body)
        else:
            print_body(body)
        return EXIT_OK
    if not isinstance(body, dict):
        print(f"agent 回的 {command} 不是 JSON 对象：{body!r}", file=sys.stderr)
        return EXIT_REQUEST_FAILED
    print_body(body)
    print(f"agent 回了错误：{body.get('error', '未知')}", file=sys.stderr)
    return EXIT_REQUEST_FAILED


def _payload(op: str, args: argparse.Namespace) -> object:
    """按 **op 名**而不是子命令名分支：`product-disable` → `product.disable`，两者拼写不同。"""
    if op == "call":
        return {"target": args.alias, "args": list(args.args)}
    if op in ("points.enable", "points.disable"):
        return {"alias": args.alias}
    if op in ("product.enable", "product.disable"):
        return {"name": args.name}
    return None


def run(command: str, instance: AgentInstance, args: argparse.Namespace) -> int:
    try:
        client = game_ipc.Client.connect(instance.pid, instance.start_time)
    except game_ipc.IpcNotStarted as exc:
        print(f"没有在跑的 agent：pid {instance.pid} 那一趟的管道不在了（{exc}）",
              file=sys.stderr)
        return EXIT_NO_AGENT
    except (game_ipc.IpcError, OSError) as exc:
        print(f"连不上 agent（pid {instance.pid}）：{exc}", file=sys.stderr)
        return EXIT_NO_AGENT
    with client:
        try:
            body = client.request(OPS[command], _payload(OPS[command], args),
                                  timeout=_request_timeout(args))
        except (game_ipc.IpcError, OSError) as exc:
            print(f"{command} 失败（pid {instance.pid}）：{exc}", file=sys.stderr)
            return EXIT_REQUEST_FAILED
    try:
        return _print_body(command, body)
    except ValueError as exc:
        print(f"agent 回的 {command} 不合协议 v{game_ipc.PROTOCOL_VERSION}：{exc}",
              file=sys.stderr)
        return EXIT_REQUEST_FAILED


def _request_timeout(args: argparse.Namespace) -> float | None:
    """`--timeout-ms` 只管本机等多久；没给就用 `Client` 的默认值。"""
    milliseconds = getattr(args, "timeout_ms", None)
    return None if milliseconds is None else milliseconds / 1000


def _parse_args(text: str) -> tuple[int, ...]:
    """`1,0x10` → `(1, 16)`：任意长度，逐项十进制或 `0x` 十六进制。

    长度不在这里判：每个别名的签名只有 agent 知道，多给少给由它回 `bad_alias` ——
    在这里截断或补齐只会把「参数给错了」变成「那个参数是 0」。
    """
    parts = [part.strip() for part in text.split(",")]
    if not all(part for part in parts):
        raise argparse.ArgumentTypeError(f"--args 里有空项：{text!r}")
    values: list[int] = []
    for part in parts:
        base = 16 if part[:2].lower() == "0x" else 10
        try:
            values.append(int(part, base))
        except ValueError as exc:
            raise argparse.ArgumentTypeError(
                f"--args 里 {part!r} 不是十进制或 0x 十六进制整数：{text!r}") from exc
    return tuple(values)


def _positive_ms(text: str) -> int:
    try:
        value = int(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"不是整数毫秒：{text!r}") from exc
    if value <= 0:
        raise argparse.ArgumentTypeError(f"毫秒要正数：{text!r}")
    return value


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="驱动游戏进程内的 agent（命名管道，设计 §7）")
    parser.add_argument("--pid", type=int,
                        help="只在这一个进程的实例里挑最新；默认跨进程取最新")
    commands = parser.add_subparsers(dest="op", required=True)
    commands.add_parser("ping", help="确认服务端还活着")
    commands.add_parser("status", help="state / 逐 point / capture 水位 / pump")
    call = commands.add_parser("call", help="调点表里的一个函数（按别名）")
    call.add_argument("alias", help="点表别名（表外名字由 agent 报 unsupported_target）")
    call.add_argument("--args", type=_parse_args, default=(),
                      help="逗号分隔的整数表，按签名的槽顺序；每项十进制或 0x 十六进制，"
                           "例如 1,0x10（默认空表）")
    call.add_argument("--timeout-ms", type=_positive_ms, default=None,
                      help="等响应最多多少毫秒（只约束本机等待；agent 自己的预算是 10 s）")
    enable = commands.add_parser("points.enable", help="重新启用一个点（别名）")
    enable.add_argument("alias", help="点表别名，例如 sim.do")
    disable = commands.add_parser("points.disable", help="停用一个点（别名）")
    disable.add_argument("alias", help="点表别名，例如 sim.do")
    commands.add_parser("capture-read", help="原始捕获快照（不消费 ring，也不落盘）")
    commands.add_parser("capture-flush", help="把 capture 环落盘（整环截断重写，环不清空）")
    commands.add_parser("products", help="列出产品：state / active / 点计数 / needs")
    product_enable = commands.add_parser(
        "product-enable", help="按产品名重新启用（只翻 active 位；stop 跑完才允许）")
    product_enable.add_argument("name", help="产品名，例如 simplexc")
    product_disable = commands.add_parser(
        "product-disable", help="按产品名停用（只翻 active 位，stop 延迟到下一个 tick）")
    product_disable.add_argument("name", help="产品名，例如 simplexc")
    return parser


def main(argv: list[str]) -> int:
    args = build_parser().parse_args(argv)
    try:
        instance = latest_instance(args.pid)
    except CliError as exc:
        print(f"没有在跑的 agent：{exc}", file=sys.stderr)
        return EXIT_NO_AGENT
    if instance is None:
        where = paths.agent_root()
        if args.pid is None:
            print(f"没有在跑的 agent：{where} 下没有 agent.pipe", file=sys.stderr)
        else:
            print(f"没有在跑的 agent：{where} 下没有 pid {args.pid} 的 agent.pipe",
                  file=sys.stderr)
        return EXIT_NO_AGENT
    return run(args.op, instance, args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
