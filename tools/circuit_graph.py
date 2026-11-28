"""离线电路图：从已验身份的归档构 `graph.json`，或按节点/网/行号查询。

只用现场证据：层级取元件记录的父永久 ID，端口/网取 `generate_enter` 的端口正文，
源码关联取 `.si` 里元件注释与实际读写行。没有证据的关系显示「未知」，不从注释邻近、
重放偏移或同槽多次写推成连接。
"""

import argparse
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from services.bench_evidence import canonical_source  # noqa: E402  (路径注入之后)
from services.circuit_graph import (  # noqa: E402
    GraphRejected, describe_line, describe_net, describe_node, load_graph, parse_archive,
    validate_graph,
)
from services.circuit_graph_html import render_html  # noqa: E402

BOARDS = {'feedback', 'rv32im'}


def _fail(message):
    print(f'reject: {message}', file=sys.stderr)
    return 1


def _parse_board(text):
    if text not in BOARDS:
        raise argparse.ArgumentTypeError(f'unknown board: {text}（可选 {sorted(BOARDS)}）')
    return text


def _load(source: Path, board: str | None):
    """归档目录 → 现场构图；`graph.json` → 读图并按来源绑定复算。"""
    if source.is_dir():
        return parse_archive(source, board or 'feedback')
    if not source.is_file():
        raise GraphRejected(f'输入既不是归档目录也不是图文件：{source}')
    graph = load_graph(source)
    validate_graph(graph)
    expected = board or graph['request']['board']
    if graph['request']['board'] != expected:
        raise GraphRejected(f'图记录的板 {graph["request"]["board"]} 与请求的板 {expected} 不符')
    archive = Path(graph['request']['archive_dir'])
    if not archive.is_dir():
        raise GraphRejected(f'图声称的来源归档不存在：{archive}')
    # 来源绑定：重算一遍，任何一项不符都拒绝（换源、跨请求、改过的图都落在这里）。
    fresh = parse_archive(archive, graph['request']['board'])
    for key in ('session_id', 'pid', 'request_index', 'si_sha256', 'canonical_sha256'):
        if fresh['request'][key] != graph['request'][key]:
            raise GraphRejected(f'图与来源归档的 {key} 不符：{graph["request"][key]} != '
                                f'{fresh["request"][key]}')
    return graph


def command_report(args):
    graph = _load(args.source, args.board)
    # 渲染在内存里先做完：失败时不留半份报告。
    payload = json.dumps(graph, ensure_ascii=False, indent=2, sort_keys=True) + '\n'
    page = render_html(graph)
    out = args.out
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        raise GraphRejected(f'输出目录已存在且非空，不覆盖：{out}')
    out.mkdir(parents=True, exist_ok=True)
    (out / 'graph.json').write_text(payload, encoding='utf-8', newline='\n')
    (out / 'index.html').write_text(page, encoding='utf-8', newline='\n')
    print(f'graph: {(out / "graph.json").resolve()}')
    print(f'report: {(out / "index.html").resolve()}')
    return 0


def command_inspect(args):
    chosen = [name for name in ('node', 'net', 'line') if getattr(args, name) is not None]
    if len(chosen) != 1:
        raise GraphRejected('inspect 需要且只需要 --node / --net / --line 之一')
    graph = _load(args.source, args.board)
    if args.node is not None:
        text = describe_node(graph, args.node)
    elif args.net is not None:
        text = describe_net(graph, args.net)
    else:
        text = describe_line(graph, args.line)
    print(text)
    return 0


def build_parser():
    parser = argparse.ArgumentParser(prog='circuit_graph',
                                     description='离线电路图：由已验身份的归档构图并查询')
    sub = parser.add_subparsers(dest='command', required=True)

    common = dict(help='归档目录或 graph.json')
    report = sub.add_parser('report', help='生成 graph.json 与离线 index.html')
    report.add_argument('source', type=Path, **common)
    report.add_argument('--board', type=_parse_board, help='归档的预期板；缺省 feedback')
    report.add_argument('--out', type=Path, required=True, help='新建的输出目录')
    report.set_defaults(func=command_report)

    inspect = sub.add_parser('inspect', help='按节点、网或 .si 行号查询')
    inspect.add_argument('source', type=Path, **common)
    inspect.add_argument('--board', type=_parse_board, help='归档的预期板；缺省 feedback')
    group = inspect.add_mutually_exclusive_group()
    group.add_argument('--node', type=int, help='元件记录下标')
    group.add_argument('--net', type=int, help='网 id')
    group.add_argument('--line', type=int, help='.si 行号（1-based）')
    inspect.set_defaults(func=command_inspect)
    return parser


def main(argv):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except GraphRejected as error:
        return _fail(error)
    except (OSError, ValueError, KeyError, TypeError) as error:
        return _fail(f'{type(error).__name__}: {error}')


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    raise SystemExit(main(sys.argv[1:]))
