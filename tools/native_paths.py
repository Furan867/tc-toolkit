#!python3
"""`native/facility/` 里生成物与它们的头在哪：**唯一拼写处**。

为什么要有这个模块：`gen_points.py` 往这儿写、`check_hooks.py` 从这儿读，两份硬编码看着能用，
但改目录时只改一处就得到最坏的失败形态 —— 生成器把文件写回**已删的目录并把它复活**，
而读者继续解析旧的（它不报错，只是新加的点不生效）。所以路径只在这一个文件里出现一次。

`gen_points.py` 与 `check_hooks.py` 都 `import native_paths`（同目录，无需装包）。
"""
from __future__ import annotations

from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent     # tc-toolkit/
NATIVE = REPO_ROOT / "native"

# 设施本体。重组前叫 native/agent/，设计 v6 §3 改成按功能分组后的这一处 —— 全仓只有这一行还写它。
FACILITY = NATIVE / "facility"
# 生成物住的组：点表与 thunk 是 attach 层的东西（它们只被 dispatch 用）。
ATTACH = FACILITY / "attach"

POINTS_GEN = ATTACH / "points_gen.c"
THUNKS_GEN = ATTACH / "thunks_gen.c"
# 生成物 include 的两个头。留在 `attach/` 且保持 `.h`：生成物是 C，要 include 它们。
POINTS_H = ATTACH / "points.h"
THUNK_ABI_H = ATTACH / "thunk_abi.h"
