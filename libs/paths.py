"""`tmp/` 与 `data/` 的唯一解析点：谁要这两棵树下的路径都从这里拿。

布局是 Python 服务、freq 工具、hotspot 与 C 侧转发层共用的约定；散着拼路径时，
迁一次目录就要全仓找一遍（`hook.log` 从 `opt/` 迁到 `hook/`、整棵树从 `work/`
拆成 `tmp/` + `data/` 都吃过这个亏）。所以路径只在这里算，别处一律引用。

两棵树的分界是**能不能删**：`tmp/` 下是可随时清掉的当次产物（转发层捕获、改写器
工作区、run 日志），`data/` 下是跨会话保留的数据（语料、主频采样、符号表）。

本模块**只依赖 `pathlib`** —— 它被 `libs/` 内外几乎所有模块 import，引别的
`libs`/`tools` 模块会成环。

只给路径，不给语义：两个候选之间的选择规则（`hook_log` 的 mtime 选边）留在
`libs/hook_log.py`，那是解析语义，不是路径。
"""
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TMP = REPO_ROOT / "tmp"
DATA = REPO_ROOT / "data"


def hook_dir() -> Path:
    """转发层捕获（`hook_src_NNN.si` / `hook_out_NNN.bin` / `manifest.tsv`）与 `hook.log`。"""
    return TMP / "hook"


def opt_dir() -> Path:
    """改写器工作区（`NNN.raw.bin` / `NNN.opt.bin`）—— 改写前与改写后的中间产物。"""
    return TMP / "opt"


def freq_dir() -> Path:
    """主频采样数据 —— 跨会话保留，别当临时目录清。"""
    return DATA / "freq"


def tmp_dir() -> Path:
    """可随时删的临时文件（run 日志、配置备份、一次性探查脚本）。"""
    return TMP


def hook_corpus_dir() -> Path:
    """固化下来的编译 hook 捕获语料，按来源分子目录（`all` / `1` / `error-level` / `sb`）。

    与 `hook_dir()` 的区别：那里是「这一趟加载刚抓下来的、会被下次加载清空」，
    这里是跨会话保留的参考产物，判据与重编译都拿它当输入。
    """
    return DATA / "hook-corpus"


def hook_log_candidates() -> tuple[Path, Path]:
    """`hook.log` 的候选路径，**顺序即优先级**：先是新位置，后是迁移前的位置。

    两个都在时按 mtime 选边 —— 规则见 `libs/hook_log.resolve()`。
    """
    return hook_dir() / "hook.log", opt_dir() / "hook.log"


def agent_root() -> Path:
    """所有 agent 加载实例的根：`tmp/agent/`，每个实例一个 `<pid>_<starttime>` 子目录。"""
    return TMP / "agent"


def agent_dir(pid: int, start_time: int) -> Path:
    """一次 agent 加载的目录：`tmp/agent/<pid>_<starttime>/`。

    带进程启动时间是因为 PID 会被复用：只有 `(pid, starttime)` 才唯一确定一次加载，
    单靠 PID 会连到上一局留下的管道上。
    """
    return agent_root() / f"{pid}_{start_time}"


def agent_pipe_file(pid: int, start_time: int) -> Path:
    """loader 写管道名的唯一位置（`agent.pipe`）；客户端从这里发现管道，别处不拼。"""
    return agent_dir(pid, start_time) / "agent.pipe"
