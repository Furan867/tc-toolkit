"""离线渲染 graph.json v1 为单文件交互 HTML。

分工：本模块只认 docs/specs/2026-11-28-circuit-graph-json.md 的字段，不解析原始归档。
所有数据内嵌为 JSON，`file://` 双击可开，不外链脚本/字体，不需要本地服务。
"""

import json
from pathlib import Path


class RenderError(ValueError):
    """图数据不足以渲染：字段缺失或引用不自洽。"""


def render_html(graph: dict) -> str:
    payload = json.dumps(graph, ensure_ascii=False, separators=(',', ':'))
    return _TEMPLATE.replace('__GRAPH_JSON__', payload.replace('</', '<\\/'))


def write_html(graph: dict, out: Path) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(render_html(graph), encoding='utf-8', newline='\n')
    return out


_TEMPLATE = r"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>电路图</title>
<style>
:root { color-scheme: light dark; --fg:#1b1b1b; --dim:#6a6a6a; --bg:#fbfbfb; --line:#d8d8d8;
        --accent:#0b6bcb; --warn:#a8590a; --in:#2f7d32; --out:#8a3ab0; --hl:#fff3c4; }
@media (prefers-color-scheme: dark) {
  :root { --fg:#e6e6e6; --dim:#9a9a9a; --bg:#1c1c1e; --line:#3a3a3c; --accent:#6cb4ff;
          --warn:#e0a355; --in:#7dc47f; --out:#c79ae0; --hl:#3d3520; }
}
* { box-sizing: border-box; }
body { margin:0; font:13px/1.5 Consolas, "Cascadia Mono", monospace; color:var(--fg); background:var(--bg); }
header { padding:6px 12px; border-bottom:1px solid var(--line); display:flex; gap:16px; flex-wrap:wrap;
         align-items:baseline; position:sticky; top:0; background:var(--bg); z-index:2; }
header b { font-weight:600; }
nav { padding:6px 12px; border-bottom:1px solid var(--line); }
main { display:grid; grid-template-columns: minmax(0,1fr) minmax(0,1.2fr); gap:0; height:calc(100vh - 78px); }
section { overflow:auto; padding:8px 12px; }
section + section { border-left:1px solid var(--line); }
a { color:var(--accent); text-decoration:none; cursor:pointer; }
a:hover { text-decoration:underline; }
button { font:inherit; background:none; color:var(--accent); border:0; padding:0; cursor:pointer; }
button.crumb { color:var(--dim); }
.crumb-sep { color:var(--dim); margin:0 4px; }
.node { padding:2px 0; }
.node.sel { background:var(--hl); }
.dim { color:var(--dim); }
.tag { display:inline-block; min-width:2.2em; color:var(--dim); }
.dir-in { color:var(--in); }
.dir-out { color:var(--out); }
.warn { color:var(--warn); }
pre { margin:2px 0 6px; padding:4px 8px; background:rgba(127,127,127,.10); border-left:2px solid var(--line);
      white-space:pre-wrap; word-break:break-all; }
pre .ln { color:var(--dim); user-select:none; }
h3 { font-size:13px; margin:12px 0 4px; font-weight:600; }
ul { margin:2px 0 8px; padding-left:18px; }
li { margin:1px 0; }
.unknown { color:var(--warn); font-style:italic; }
input[type=search] { font:inherit; width:12em; background:transparent; color:var(--fg);
                     border:1px solid var(--line); padding:1px 4px; }
table { border-collapse:collapse; }
td, th { text-align:left; padding:1px 10px 1px 0; font-weight:normal; vertical-align:top; }
</style>
</head>
<body>
<header>
  <span><b>电路图</b> <span class="dim" id="meta"></span></span>
  <span id="evid"></span>
  <span><label>搜索 <input type="search" id="q" placeholder="节点/网/行号"></label></span>
</header>
<nav id="crumbs"></nav>
<main>
  <section id="left"></section>
  <section id="right"></section>
</main>
<script id="graph" type="application/json">__GRAPH_JSON__</script>
<script>
"use strict";
const G = JSON.parse(document.getElementById('graph').textContent);
const byNode = new Map(), byNet = new Map(), lineOwner = new Map(), comp = new Map();
const commentOwner = new Map();
for (const n of G.nodes) byNode.set(n.index, n);
for (const w of G.nets) byNet.set(w.id, w);
for (const c of (G.source_lines.components || [])) {
  comp.set(c.node + '@' + c.mode, c);
  if (!commentOwner.has(c.comment_line)) commentOwner.set(c.comment_line, []);
  commentOwner.get(c.comment_line).push(c);
  for (const r of [...(c.reads||[]), ...(c.writes||[]), ...(c.unbound||[])]) {
    if (!lineOwner.has(r.line)) lineOwner.set(r.line, []);
    lineOwner.get(r.line).push({c, kind: (c.reads||[]).includes(r) ? 'read'
                                  : (c.writes||[]).includes(r) ? 'write' : 'unbound', rec: r});
  }
}
const ports = new Map();
for (const p of (G.ports || [])) {
  const k = p.node;
  if (!ports.has(k)) ports.set(k, []);
  ports.get(k).push(p);
}
function dirName(d) { return d === 'in' ? '入' : '出'; }
function nodeLink(i) { return '<a data-node="' + i + '">' + i + '</a>'; }
function netLink(n) { return '<a data-net="' + n + '">' + n + '</a>'; }
function lineLink(l) { return '<a data-line="' + l + '">' + l + '</a>'; }
function esc(s) { return String(s).replace(/[&<>"]/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c])); }
function kindName(n) { return n.kind_name || ('kind ' + n.kind); }
function kidsOf(i) { return G.nodes.filter(n => n.parent === i); }
function portsOf(i, dir) { return (ports.get(i) || []).filter(p => p.direction === dir); }
const MAX_INLINE = 12;
function linkList(items, self) {
  // 网 1 在 RV32IM 档里有 66 驱动 / 127 读者，全列会把右边挤爆；超出就折起来只给数字。
  const shown = items.slice(0, MAX_INLINE).map(self);
  if (items.length > MAX_INLINE) shown.push('…共 ' + items.length + ' 个');
  return shown.join(', ');
}
function netMates(net, self) {
  const w = byNet.get(net);
  if (!w) return { unknown: true };
  return { drivers: w.drivers.filter(d => !self || d[0] !== self.node || self.direction !== 'out'),
           readers: w.readers.filter(r => !self || r[0] !== self.node || self.direction !== 'in') };
}
function matesHtml(net, self) {
  const m = netMates(net, self);
  if (m.unknown) return '<span class="unknown">未知（该网缺少证据）</span>';
  const parts = [];
  if (m.drivers.length) parts.push('驱动 ' + linkList(m.drivers, d => nodeLink(d[0])));
  if (m.readers.length) parts.push('读者 ' + linkList(m.readers, r => nodeLink(r[0])));
  if (!parts.length) parts.push('<span class="unknown">无其他端口连接到该网</span>');
  return parts.join('；');
}
function srcHtml(node, mode) {
  const c = comp.get(node + '@' + mode);
  if (!c) return '';
  const row = (r, cls) => '<div class="' + cls + '">' + lineLink(r.line) + ' ' +
    (r.nets ? '网 ' + r.nets.map(netLink).join(', ') : '') + '</div>';
  const code = r => '<pre><span class="ln">' + r.line + '│</span>' + esc(r.text || '') + '</pre>';
  let s = '<h3>' + mode + ' 源码 <span class="dim">注释行 ' + lineLink(c.comment_line) +
          '，体 ' + c.body_start + '–' + c.body_end + '</span></h3>';
  s += '<pre><span class="ln">' + c.comment_line + '│</span>' + esc(c.comment_text || '') + '</pre>';
  for (const r of (c.reads || [])) s += row(r, '') + code(r);
  for (const r of (c.writes || [])) s += row(r, '') + code(r);
  for (const r of (c.port_lines || [])) {
    s += '<div class="dim">' + lineLink(r.line) + ' 绑定端口 ' + dirName(r.direction) + ' pin ' +
         r.pins.join(',') + ' ← 网 ' + netLink(r.net) + '</div>';
  }
  for (const r of (c.unbound || [])) {
    s += row(r, 'unknown') + code(r) + '<div class="unknown">未关联到端口（不反推成连接）</div>';
  }
  return s;
}
function nodeView(i) {
  const n = byNode.get(i);
  if (!n) return '<p class="unknown">该归档没有下标为 ' + i + ' 的元件</p>';
  let s = '<h3>元件 ' + i + ' <span class="dim">' + esc(kindName(n)) + '，永久 ID ' +
          esc(n.permanent_id) + '</span></h3>';
  s += '<table><tr><th>父</th><td>' + (n.parent === null ? '<span class="dim">无父</span>'
        : nodeLink(n.parent) + ' <span class="dim">' + esc(n.parent_permanent_id) + '</span>') + '</td></tr>';
  const kids = kidsOf(i);
  s += '<tr><th>子元件</th><td>' + (kids.length ? kids.map(k => nodeLink(k.index)).join(', ')
        : '<span class="dim">无</span>') + '</td></tr></table>';
  for (const dir of ['in', 'out']) {
    const ps = portsOf(i, dir);
    s += '<h3><span class="dir-' + dir + '">' + dirName(dir) + '</span> 端口</h3>';
    if (!G.evidence.ports) {
      s += '<p class="unknown">未知：该归档没有端口正文，不能当作没有连接</p>';
      continue;
    }
    if (!ps.length) { s += '<p><span class="dim">该元件此方向没有端口</span></p>'; continue; }
    s += '<ul>';
    for (const p of ps) {
      s += '<li><span class="tag">pin ' + p.pin + '</span>网 ' + netLink(p.net) +
           ' <span class="dim">' + p.bits + ' 位</span> → ' + matesHtml(p.net, p) +
           (p.driver_count !== 1 ? ' <span class="warn">[' + p.driver_count + ' 驱动标记]</span>' : '') +
           '</li>';
    }
    s += '</ul>';
  }
  for (const mode of Object.keys(G.source_lines.modes || {})) s += srcHtml(i, mode);
  if (!comp.has(i + '@refresh') && !comp.has(i + '@run')) {
    s += '<p class="unknown">未知：该元件在两段源码里都没有可绑定的注释行</p>';
  }
  return s;
}
function netView(id) {
  const w = byNet.get(id);
  if (!w) return '<p class="unknown">该归档没有网 ' + id + '</p>';
  let s = '<h3>网 ' + id + ' <span class="dim">' + (w.bits || '?') + ' 位</span></h3>';
  if (!G.evidence.ports) return s + '<p class="unknown">未知：该归档没有端口正文</p>';
  s += '<table><tr><th>驱动 (' + w.drivers.length + ')</th><td>' +
       (w.drivers.length ? linkList(w.drivers, d => nodeLink(d[0]) + ' <span class="dim">pin ' + d[1] + '</span>') : '<span class="unknown">无</span>') +
       '</td></tr><tr><th>读者 (' + w.readers.length + ')</th><td>' +
       linkList(w.readers, r => nodeLink(r[0]) + ' <span class="dim">pin ' + r[1] + '</span>') +
       '</td></tr></table>';
  if (w.drivers.length > 1) s += '<p class="warn">多驱动：互斥性未证，不能据此声称任一驱动可省。</p>';
  const dc = new Set((G.ports || []).filter(p => p.net === id).map(p => p.driver_count));
  if (dc.size) s += '<p class="dim">端口项的驱动标记：' + [...dc].join(' / ') + '（语义未证，仅原始读数）</p>';
  return s;
}
function lineView(l) {
  const owners = lineOwner.get(l);
  const heads = commentOwner.get(l);
  const mode = Object.entries(G.source_lines.modes || {}).find(([, m]) => m.start_line <= l && l <= m.end_line);
  let s = '<h3>行 ' + l + (mode ? ' <span class="dim">' + mode[0] + '</span>' : '') + '</h3>';
  if (heads && heads.length) {
    for (const c of heads) {
      s += '<p>这是元件 ' + nodeLink(c.node) + ' 在 ' + c.mode + ' 的注释头，主体 ' +
           c.body_start + '–' + c.body_end + '</p><pre><span class="ln">' + l + '│</span>' +
           esc(c.comment_text || '') + '</pre>';
    }
    return s;
  }
  if (!owners || !owners.length) return s + '<p class="unknown">未知：该行没有绑定到元件的读写</p>';
  for (const o of owners) {
    s += '<p>元件 ' + nodeLink(o.c.node) + ' <span class="dim">' + o.c.mode + '，' + o.kind + '</span></p>';
    s += '<pre><span class="ln">' + l + '│</span>' + esc(o.rec.text || '') + '</pre>';
    if (o.rec.nets) {
      for (const n of o.rec.nets) {
        const w = byNet.get(n);
        s += '<p>网 ' + netLink(n) + '：' + (w ? (w.drivers.length + ' 驱动 / ' + w.readers.length + ' 读者')
             : '<span class="unknown">未知</span>') + '</p>';
      }
    }
  }
  return s;
}
function crumbs(state) {
  const out = ['<button class="crumb" data-home="1">层级</button>'];
  if (state.kind !== 'node' && state.node !== null) {
    out.push('<span class="crumb-sep">›</span><a data-node="' + state.node + '">元件 ' + state.node + '</a>');
  }
  if (state.kind === 'node') out.push('<span class="crumb-sep">›</span><span>元件 ' + state.value + '</span>');
  if (state.kind === 'net') out.push('<span class="crumb-sep">›</span><span>网 ' + state.value + '</span>');
  if (state.kind === 'line') out.push('<span class="crumb-sep">›</span><span>行 ' + state.value + '</span>');
  return out.join('');
}
let state = {kind: 'home', value: null, node: null};
function home() {
  const roots = G.nodes.filter(n => n.parent === null);
  let s = '<h3>层级概览 <span class="dim">' + G.nodes.length + ' 元件，' + (G.nets || []).length +
          ' 网，' + roots.length + ' 个无父元件</span></h3>';
  const walk = (n, depth) => {
    const kids = kidsOf(n.index);
    let h = '<div class="node" style="padding-left:' + (depth * 12) + 'px">' + nodeLink(n.index) +
            ' <span class="dim">' + esc(kindName(n)) + '</span>';
    if (kids.length) h += ' <span class="dim">(' + kids.length + ' 子)</span>';
    h += '</div>';
    const limit = depth < 1 ? kids.length : Math.min(kids.length, 0);
    for (const k of kids.slice(0, limit)) h += walk(k, depth + 1);
    if (kids.length > limit) {
      h += '<div style="padding-left:' + ((depth + 1) * 12) + 'px"><a data-node="' + n.index +
           '">展开 ' + (kids.length - limit) + ' 个子元件 →</a></div>';
    }
    return h;
  };
  for (const r of roots) s += walk(r, 0);
  if (G.evidence.ports) {
    const multi = (G.nets || []).filter(w => w.drivers.length > 1).slice(0, 10);
    s += '<h3>多驱动网（前 10 个，共 ' + (G.nets || []).filter(w => w.drivers.length > 1).length + '）</h3><ul>';
    for (const w of multi) s += '<li>网 ' + netLink(w.id) + ' <span class="dim">' + w.drivers.length + ' 驱动</span></li>';
    s += '</ul>';
  } else {
    s += '<p class="unknown">未知：该归档没有端口正文，网与端口关系不可给出</p>';
  }
  return s;
}
function right(state) {
  if (state.kind === 'net') return netView(state.value);
  if (state.kind === 'line') return lineView(state.value);
  if (state.node !== null) return nodeView(state.node);
  return '<p class="dim">选一个元件、网或行号。</p>';
}
function left(state) {
  // 选中网或行号时，左栏留在层级概览，这样才能继续往下走；详情统一放右栏。
  if (state.kind === 'node') return nodeView(state.value);
  return home();
}
function draw() {
  document.getElementById('crumbs').innerHTML = crumbs(state);
  document.getElementById('left').innerHTML = left(state);
  document.getElementById('right').innerHTML =
    state.kind === 'node' ? (state.node !== null && state.node !== state.value
      ? '<p class="dim">上一个：元件 ' + nodeLink(state.node) + '</p>' + nodeView(state.node) : '<p class="dim">点左边的端口、网或行号继续。</p>')
      : right(state);
}
function goto(hash) {
  const [kind, value] = hash.split(':');
  if (kind === 'node') state = {kind: 'node', value: +value, node: +value};
  else if (kind === 'net') state = {kind: 'net', value: +value, node: state.node};
  else if (kind === 'line') state = {kind: 'line', value: +value, node: state.node};
  else state = {kind: 'home', value: null, node: null};
  draw();
}
document.addEventListener('click', ev => {
  const t = ev.target.closest('a,button');
  if (!t) return;
  if (t.dataset.home) { location.hash = ''; }
  else if (t.dataset.node) { location.hash = 'node:' + t.dataset.node; }
  else if (t.dataset.net) { location.hash = 'net:' + t.dataset.net; }
  else if (t.dataset.line) { location.hash = 'line:' + t.dataset.line; }
  else return;
  ev.preventDefault();
});
document.getElementById('q').addEventListener('keydown', ev => {
  if (ev.key !== 'Enter') return;
  const v = ev.target.value.trim();
  const m = /^(?:#|node:?\s*)(\d+)$/i.exec(v);
  if (m) { location.hash = 'node:' + m[1]; return; }
  const n = /^(?:net:?\s*)(\d+)$/i.exec(v);
  if (n) { location.hash = 'net:' + n[1]; return; }
  const l = /^(?:line:?\s*)(\d+)$/i.exec(v);
  if (l) { location.hash = 'line:' + l[1]; return; }
  if (/^\d+$/.test(v)) { location.hash = 'node:' + v; }
});
window.addEventListener('hashchange', () => goto(location.hash.slice(1)));
const req = G.request;
document.getElementById('meta').textContent =
  req.board + ' · 请求 ' + req.request_index + ' · ' + req.si_lines + ' 行 · ' + req.si_sha256.slice(0, 12);
document.getElementById('evid').innerHTML = '证据：层级 ' + (G.evidence.hierarchy ? '有' : '无') +
  ' · 端口 ' + (G.evidence.ports ? '有' : '无') + ' · 源码行 ' + (G.evidence.source_lines ? '有' : '无');
goto(location.hash.slice(1));
</script>
</body>
</html>
"""
