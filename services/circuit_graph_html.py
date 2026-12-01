"""离线渲染 `graph.json` v1 为单文件交互 HTML。

分工：本模块只认 `docs/specs/2026-11-28-circuit-graph-json.md` 的字段，不解析原始归档。
页面的结构、样式与脚本在 `services/circuit_graph_page.html`（同目录资源），构建时把图的 JSON
内嵌进去。`file://` 双击可开，不外链脚本/字体，不需要本地服务。
"""

import json
from pathlib import Path

PAGE = Path(__file__).with_name('circuit_graph_page.html')
PLACEHOLDER = '__GRAPH_JSON__'


class RenderError(ValueError):
    """图数据不足以渲染：字段缺失或引用不自洽。"""


def render_html(graph: dict) -> str:
    if PLACEHOLDER not in PAGE.read_text(encoding='utf-8'):
        raise RenderError(f'页面模板缺占位符 {PLACEHOLDER}：{PAGE}')
    # `</` 必须转义：图里含 .si 原文，出现 `</script` 会提前闭合内嵌脚本块。
    payload = json.dumps(graph, ensure_ascii=False, separators=(',', ':')).replace('</', '<\\/')
    return PAGE.read_text(encoding='utf-8').replace(PLACEHOLDER, payload)


def write_html(graph: dict, out: Path) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(render_html(graph), encoding='utf-8', newline='\n')
    return out
