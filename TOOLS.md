# 工具

每个工具的用途与状态。**用法细节看各自的 docstring**（`python tools/<x>.py --help`）；
踩过的坑在 [`pitfalls.md`](pitfalls.md)，结论在 [`facts.md`](facts.md)，项目结构在 [`map.md`](map.md)。

图例：✅ 可用 ｜ ⚠️ 有前提 ｜ ❌ 已废弃

## 性能剖析链（主线）

| 工具 | 作用 | 状态 |
|---|---|---|
| `perf_opt/cli.py` | 构建 / 部署 / 查询转发层（子命令 `build-deploy`、`status`…） | ✅ |

## 源码与产物

| 工具 | 作用 | 状态 |
|---|---|---|
| `native/compile/compile_hook.c` → `simplexc/build/compile_hook.dll` | **转发层**：劫持 `compile()`，拿源码与产物，并记 `tmp/hook/manifest.tsv`（flags / Result 5 字段 / sha256） | ✅ |
| `perf_opt/rewrite.py`（本体 `perf_opt/optimizer/core.py`） | 机器码改写器：四态 + 两条规则 + 锚点协议 | ✅ |
| `check_shift_equiv.py` | 把改写前后的字节真跑一遍，验证语义等价 | ✅ |
| `try_compile_dll.py` | 离线加载 `compile.dll` 调 `compile()` | ✅ ⚠️ 须从游戏目录运行 |
| `perf_opt/optimizer/analyze.py` | 量化 JIT 机器码的冗余（带解析自检） | ✅ |

## 动态分析（对运行中的游戏）

| 工具 | 作用 | 状态 |
|---|---|---|
| `winmem.py` | 公共基础设施：进程 / 内存只读访问 | ✅ |
| `term.py` | 公共基础设施：终端着色 | ✅ |
| `read_freq.py` | 读当前实测主频（UI 上那个 MHz） | ✅ |
| `watch_freq.py` | 被动主频采样器，按编译区间出总结 | ✅ |
| `simctl.py` | 重编译 / 运行 / 停止（供实验脚本 import） | ✅ |
| `check_hooks.py` | 读进程内存，判断点表里每个点是 `HOOKED` / `CLEAN` / `MISMATCH` | ✅ |

**simctl 的操作约定**（踩过才写在这里，别散到 `facts.md` 里）：

- `run` 注入 F6，是**运行/暂停切换**，不是「确保在运行」；连发两次等于没发。
- `recompile` 注入 Ctrl+Z / Ctrl+Shift+Z（按净消耗交替），会让游戏重建场景 →
  **仿真停在停止状态**；要采样必须再 `run()`。
- 改 `opt.ini`（切 `compiler` / `rewrite`）后必须先 `recompile()` 才生效，再 `run()` 恢复运行，然后才采。
- 三者都要求**游戏窗口在前台**；脚本化时会抢焦点。

## 静态逆向（对 exe / dll）

| 工具 | 作用 | 状态 |
|---|---|---|
| `decompile/pdata_bounds.py` | 函数精确边界（解析 PE `.pdata`） | ✅ 唯一可信 |
| `decompile/find_sym.py` | 按模块 / 名字 / 地址查符号 | ⚠️ `--name` 只匹配进程名 |
| `nm`（w64devkit） | **符号表的正确来源**（未 strip） | ✅ |
| `decompile/nim_demangle.py`、`decompile/demangle_dll.py`、`decompile/coff_symbols.py`、`decompile/organize_strings.py`、`decompile/pe_overlay.py` | 反编译辅助 | ❌ 已失效、路径写死或会崩游戏，别再依赖 |

## 目录约定

```
tmp/hook/      捕获的源码(.si) 与产物(.bin) + manifest.tsv + hook.log（唯一记录型日志）
tmp/opt/       转发层工作区：NNN.raw.bin / NNN.opt.bin / opt_stderr.log
tmp/           其余一次性中间产物（run 日志、判据中间物）
data/hook-corpus/  捕获的语料（all/ 等），跨会话保留
data/freq/     主频采样：freq_log.tsv（事件）与 freq_summary.txt（给人读）
data/symbols/  符号表（手工 nm 输出）
simplexc/build/   编译产物：compile_hook.dll / simplexc_cli.exe / objs/ / shell/ / cmake/
```

清空语义见 [`facts/forwarding.md`](facts/forwarding.md)。**取主频数只读 `data/freq/freq_summary.txt`**。

## 技术债

1. 上表标 ❌ 的废弃工具应择机清理
