# native/

C 与 C++ 混合。**按功能分组，依赖方向单向。**

| 目录 | 语言 | 是什么 | 依赖 |
| --- | --- | --- | --- |
| `forward/` | C | 转发**机制**：在自身模块旁找原实现、调用编号、捕获落盘、追加日志、SHA-256、读配置 | 只有 Windows API |
| `hook/` | C | **inline hook 机制**：RVA/trampoline/序言校验（`hook.[ch]`）与记录环（`ring.[ch]`） | 只有 Windows API |
| `facility/` | C++ | **hook 设施**：产品宿主。分八个组，见下 | 上面两个机制库 |
| `compile/` | C | compile **服务**：Result 形状、锚点、manifest、处理器注册表、`DllMain`、导出函数 | `forward` |
| `backend/` | C+C++ | **实现**：`simplexc.c`（进程内调 C++ 核心）、`ref.c`（转交真实 dll） | `forward` + `backend.h` |
| `loader/` | C | 注入方 `tc_loader.exe` | Windows API |

## `facility/` 的八个组

| 目录 | 放什么 |
| --- | --- |
| `include/` | 四个对外头（按读者分）+ 容量常量。**依赖根，谁都可以 include** |
| `core/` | 跨模块共享的只读状态：产品表、点绑定表、运行时（主线程 id / 在途计数）、启动相位 |
| `attach/` | 接管游戏函数：分发三种能力、点表形状、生成物（`points_gen.c` / `thunks_gen.c`） |
| `invoke/` | 调用游戏函数：单飞槽、主线程队列与帧推进 |
| `worker/` | 后台串行队列与其线程 |
| `capture/` | 记录环与日志 |
| `control/` | 管道与协议实现 |
| `lifecycle/` | 启动流程、产品生命周期、宿主锚点 |

### 四个对外头（一个头一个读者）

| 头 | 给谁 |
| --- | --- |
| `include/facility.h` | 产品（C 契约） |
| `include/facility.hh` + `facility.cc` | 产品（C++ 包装：`std::function` 回调、类型安全的 `arg_ptr`、`Desc` 工厂） |
| `include/facility_host.h` | 宿主 / loader（`tc_facility_main`、`tc_config`、`TC_START_*`） |
| `include/facility_wire.h` | 外部程序（协议版本、操作码、帧头偏移、管道名、安全位、错误码） |

产品看不到 `tc_facility_main`，宿主看不到 `tc_claim_point`。

### 依赖方向（`tools/check_deps.py` 按此判定）

```text
include/   ← 谁都可以 include
core/      ← 只依赖 include/
attach/    ← 依赖 include/ core/ capture/
invoke/    ← 依赖 include/ core/ attach/
worker/    ← 依赖 include/ core/
capture/   ← 依赖 include/ core/
control/   ← 依赖 include/ core/ 及所有功能的查询接口
lifecycle/ ← 依赖以上全部
control ↔ lifecycle、attach → capture：已批准的双向边
```

违反任何一条，`python tools/check_deps.py` 非 0 退出。

## 规则

- `forward/` 里不许出现 `compile` / `simplexc` / `opt.ini` / `tmp/` / `data/` —— 路径与配置全由壳经 `forward_init` 注入。
- `simplexc_core.h` 只许被 `backend/simplexc.c` include。
- `hook/` 里不许出现业务名（别名、产品）：目标表一律在 `facility/attach/`。
- `forward/` 与 `hook/` 互不 include。
- **`loader/` 是 native 侧唯一允许写别的进程 / 改线程上下文的地方**。
- `facility/` 的导入表不许有 `SendInput` / `SetForegroundWindow` / `ShowWindow` / `PostMessage`。
- 只有 `hook/`、`forward/` 与 `loader/` 用 C；`facility/` 是 C++23。
  生成物 `points_gen.c` / `thunks_gen.c` 保持 C（它们只是常量表，且由 Python 生成）。

## 验收

一条命令跑全部判据：

```sh
python native/tools/check.py            # build / test / gen / deps / opt / lint
python native/tools/check.py --list     # 看每步做什么
python native/tools/check.py --self-test
```

其中 `opt` 步单独验 `-O2` 下导出符号不消失 —— 那是 C++ 转写引入过的静默失败
（锚点缺 `extern` 会被优化器连同入口一起删掉），常规构建查不出来。

## 产物

| 目标 | 产物 |
| --- | --- |
| `tc_agent` | `tc_agent.dll` —— 游戏进程内的设施宿主 dll |
| `tc_loader` | `tc_loader.exe` —— 注入方 |
| `probe_product` / `dual_product` | 产品样例 dll（验收用） |
