# 设施 v6 设计

日期 2026-11-15。依据 `docs/notes/2026-11-15-architecture-conclusions.md`。

范围：**全部做** —— 接口按角色拆、产品用 C++ 写、`core/`、`pump.c` 拆分、目录重组、
设施内部转 C++。分 8 步，每步独立可验、独立可回退。

## 〇、与现有测试的冲突及处置

架构结论定「调用游戏函数只走外部，产品内部不提供 `tc_invoke`」。两个现有**测试程序**因此要改。
注意：这两处都是我们自己的测试代码，不是产品需求。

### 两个测试原来在测什么

| 测试 | 怎么用 `tc_invoke` | 测的是什么 |
| --- | --- | --- |
| `native/tests/dual_product.c` | alpha 接管 `sim.rotl`；handler 里调 `tc_invoke` 去调自己接管的函数，传 `(1,1)` 期回 `2` | 「产品能在 handler 里发起调用」这个旧能力 |
| `native/tests/call_api_test.c` | 整份测试围绕它，用自建可执行页代替真实游戏函数 | 「调用游戏函数」的语义：别名不存在 / 参数给多 / 正常传参 / void 也能成功 |

### 处置

**`dual_product.c`**：删掉 `tc_invoke` 那段（含 `ALPHA_INVOKE_TIMES` 宏与计数）。其余全留。
理由：这个能力被故意取消了，留着测试会给人「它还在」的错觉。

**`call_api_test.c`**：能力没消失，入口从产品接口搬到了外部协议。**两层都测**：

| 层 | 测什么 | 怎么做 |
| --- | --- | --- |
| 协议层 | 外部发 `call` 命令能驱动一次调用并拿到结果 | 离线 harness：起管道，用与 `libs/game_ipc.py` 同协议的客户端发请求 |
| 实现层 | 别名不存在 / `nargs` 超签名 / 正常传参 / void 返回 / `ret` 为 NULL | 改测 `tc_call_submit` |

**待查**：协议层 harness 能否离线——先查 `ipc_pipe_open` 是否要求设施已到 READY。
能离线就做成离线判据，否则降为真机验收。

## 一、编译标准

| 语言 | 标准 | 告警 |
| --- | --- | --- |
| C | **C17** | `-Wall -Werror` |
| C++ | **C++23** | `-Wall -Werror` |

**现状**：`-Wall -Werror` 已全局挂着（`native/CMakeLists.txt:27`）。

**例外**：`native/hook/` 与 `native/forward/` 各自的 `CMakeLists.txt` 里写着
`C_STANDARD 11`（target 属性优先于全局），所以 `hook.c` / `forward.c` / `ring.c` 仍按 C11 编。
**这是有意保留的**：`native/forward/CMakeLists.txt` 被 `simplexc/CMakeLists.txt:220` 引用，
而 `simplexc/CMakeLists.txt:221-222` 明确要求「拆库前后 `compile_hook.dll` 必须逐字节相同」。
动它的编译标准会让那条字节契约失效。机制层保持 C11 符合「机制要比业务活得久」。

```cmake
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_EXTENSIONS OFF)
```

`project()` 改 `LANGUAGES C CXX`。同样参数写进 `native/compile_flags.txt`（clangd 用）。

### 语言边界（最终形态）

| 部分 | 语言 |
| --- | --- |
| `native/hook/` `native/forward/` | **C**（改机器码，不能有运行时依赖） |
| 产品接口 C 头 `facility.h` | C（C 产品也要能用） |
| 产品接口 C++ 头 `facility.hh` + `facility.cc` | **C++** |
| `native/facility/` 下的 core/attach/invoke/worker/capture/control/lifecycle | **C++** |
| `native/loader/` | **C++** |
| 产品、产品样例、测试 | **C++** |

`.c` → `.cc`，`.h` → `.hh`；**保留 `facility.h`**（C 契约头）。
对外与跨库边界一律 `extern "C"`，保证 C 产品与 loader 仍能链。

## 二、四个对外头

### 总原则

一个头一个读者。产品看不到宿主的东西，宿主看不到产品的东西。

| 头 | 读者 | 语言 |
| --- | --- | --- |
| `facility.h` | 产品 | C（可被 C++ include） |
| `facility.hh` + `facility.cc` | 产品 | C++ |
| `facility_host.h` | 宿主 / loader | C |
| `facility_wire.h` | 外部程序 | C |

最终位置：`native/facility/include/`（第 7 步重组后；之前先在 `native/agent/`）。

### 2.1 `facility.h`（产品，C）

现有 19 个声明，减 `tc_facility_main`（归 host）→ **18 个留这里**。

其中 `tc_invoke` 的声明**第 1 步不动**：删声明会让 `native/tests/dual_product.c:102` 编不过
（它只 include `facility.h` 就在 handler 里调 `tc_invoke`），从而 `dual_product.dll` 产不出、
第 1 步的 md5 判据失效。声明、实现、测试三件事一起在第 3 步做。

| 函数 | 语义要点 |
| --- | --- |
| `tc_claim_point` | 只能在 `start` 窗口内调；之后 `TC_ERR_PHASE` |
| `tc_claim_verb` | 同上；`TC_ERR_TAKEN` 表示 verb 名已被占 |
| `tc_point_state_of` | 查本产品 claim 的点状态 |
| `tc_post` | 入队时判 active；返回 0 即保证 fn 跑且只跑一次 |
| `tc_capture_flush` / `tc_capture_path` | 整环截断重写；路径只读 |
| `tc_log` | 调用者线程；**现在无锁**（`facility.c:419-431` 直调 `append_line`，全文无临界区） |
| `tc_call_next` | 执行原实现 |
| `tc_return_void` / `tc_set_ret_int` | REPLACE 下写返回值 |
| `tc_arg_int` / `tc_arg_ptr` | 读槽位原值，不跟随解引用 |
| `tc_call_result` | 读原实现返回值 |
| `tc_call_product` / `tc_call_alias` | handler 里取自身句柄与点别名 |
| `tc_facility_anchor` | 链接器锚；`TC_PRODUCTS` 宏体要用 |
| `tc_facility_detach` | `TC_PRODUCTS` 展开的 `DllMain` 要用 |

**`tc_facility_anchor` / `tc_facility_detach` 必须留在产品头。**
`TC_PRODUCTS` 宏体（`facility.h:59,65,72,78`）直接调它们；搬走会让产品展开宏拿到隐式函数声明，
`-Werror` 下直接编译失败。这两个是「只由宏使用」的内部符号，不构成产品可见的能力面。

整个头包 `#ifdef __cplusplus extern "C" { #endif`——**缺这个是 C++ 产品链不上的直接原因**
（实测：18 个 API 全部 undefined reference）。

### 2.2 `facility.hh` + `facility.cc`（产品，C++23）

**只包装，不新增能力。不碰 C 核心。** 这是本轮对「造工具」最直接的产出。

| C 侧的摩擦 | C++ 侧提供 |
| --- | --- |
| 回调是裸函数指针，收不了 lambda / `std::function` | 固定槽位 trampoline：`TC_MAX_POINTS` 个静态 thunk，每条 claim 一个槽，槽里 `std::function<void(tc_call&)>`。**不能运行期造函数指针，只能预生成**（用模板 + 索引序列展开 64 个） |
| `tc_arg_ptr` 回 `void*`，C++ 要显式转换 | `template <class T> T* arg_ptr(int i)`，内部 `static_cast` |
| `tc_post` 的 `arg` 所有权靠约定 | `post(std::function<void()>)`：内部 `new` 闭包，任务体里 `delete` |
| 产品描述 7 个字段手写易错 | `tc::Desc` 工厂 |
| `TC_MAX_POINTS` 是 `facility.c:33` 私有宏 | 第 2 步先提到 `facility.h`（产品侧要用它开槽）；第 7 步统一挪进 `include/tc_capacity.h`，`facility.h` 改为 include 它 |

**不做**：虚函数基类（要改 C 侧 descriptor 结构）。

**链接约束**：产品 dll 必须带 `-static-libstdc++ -static-libgcc`。

### 2.3 `facility_host.h`（宿主 / loader，C）

```c
#include "facility.h"

typedef struct {
    const char* cfg_path;
    unsigned    flags;
} tc_config;

__declspec(dllexport) int tc_facility_main(const tc_config* cfg);
```

`tc_config` 与 `TC_START_*` 搬到这里。

### 2.4 `facility_wire.h`（外部程序，C）

**只搬常量，不造结构体、不造错误码枚举。**

| 项 | 现位置 | 处理 |
| --- | --- | --- |
| `IPC_VERSION` | `ipc.h:18` | 搬 |
| `IPC_OP_*` 11 个 | `ipc.c:43-57` | 搬 |
| `IPC_MAX_FRAME` / `IPC_HEADER_SIZE` | `ipc.c:41-42` | 搬 |
| `AGENT_PIPE_NAME_FMT` | `agent.h:13` | 搬（否则外部程序得 include 只有 loader 该看的头） |
| 帧头偏移常量 | 现在只有手拼 `+0/+4/+6/+8` | 新增具名常量，`ipc.c` 改用它。**不造 struct**：struct 描述内存布局不描述线上字节 |
| 客户端安全 flag | `game_ipc.py:121-124` 的 `SECURITY_SQOS_PRESENT` + `SECURITY_IDENTIFICATION` | 写成必用常量 + 注释说明后果 |

**错误码**：19 个手写字符串，至少 3 组语义重叠（已核实：「点表里没这个别名」在 points 路径报
`unknown_alias`（`:802`）、call 路径报 `bad_alias`（`:912`））。
处置：**只加定义、不动实现**。新头 `#define TC_WIRE_ERR_* "现有拼写"`，`ipc.c` 原文不改，
一条测试比对宏值与实际发出的字符串。违反「唯一拼写处」规矩，**故意如此**。

## 三、目标目录

```text
native/facility/
  include/         四个对外头 + 容量常量（依赖根）
    facility.h  facility.hh  facility.cc
    facility_host.h  facility_wire.h
    tc_capacity.h    TC_MAX_POINTS / TC_MAX_PRODUCTS / PRODUCT_BUSY_SLOTS / TC_MAX_ARGS
                     —— 唯一拼写处
  core/            跨模块共享的只读状态
    product.hh/cc    产品表：g_tokens / g_descs / g_product_count / g_active / g_state
                     g_pts_* / g_verbs / g_verb_count / g_stop_pending
                     + tc_core_product_at / find / count / name / needs / active / state
    point.hh/cc      点绑定表：facility_point g_points
                     + tc_core_point_owner / state / cap / handler / points_of_owner
    runtime.hh/cc    主线程 id + 每产品在途计数
    phase.hh/cc      启动相位、cfg 拷贝、g_ipc_up
  attach/          接管游戏函数
    dispatch.cc      三种能力的分支
    points.hh        点表 C 形状（tc_point / tc_sig）
    points_gen.c     生成物（保持 C，生成器产出）
    thunks_gen.c     生成物
    thunk_abi.h
    attach_internal.hh
  invoke/          调用游戏函数
    call.hh/cc       单飞槽、投递、等待
    pump.hh/cc       主线程队列与帧推进
  worker/          后台任务
    worker.hh/cc     （从 pump.cc 拆出）
  capture/         记录与日志
    capture.hh/cc
  control/         管道与协议实现
    ipc.cc
  lifecycle/       启动流程与产品生命周期
    facility.cc      启动 14 步、帧 handler、产品 start/stop/tick/ready
    host.cc          宿主导出锚点
```

### `core/` 的切法（关键）

上一版说「把状态搬进 core 就能断环」是**错的**。已核实两处：

- `tc_facility_point_info`（`facility.c:572`）要 `tc_dispatch_hits`（`dispatch.cc`，attach）
- `apply_active_to_points`（`facility.c:537`）要 `tc_dispatch_set_enabled`（attach）

放 `core/` → 新环 `core ↔ attach`；留 `lifecycle/` → 旧环照旧。**两条都坏。**

真正可行的切法（不增层）：

| 原接口 | 拆成 |
| --- | --- |
| `tc_facility_point_info`（快照带 hits） | `core/` 给纯字段；`attach/` 给 `tc_dispatch_hits`；**组合放 `control/`**（唯一消费者 `ipc.cc`） |
| `tc_facility_product_info`（快照带计数） | 同上：`core/` 给纯字段，计数由 `lifecycle/` 算完回写，`control/` 拼快照 |
| `tc_facility_product_set_active` + `apply_active_to_points` | 留 `lifecycle/`；`attach/` 新增 `tc_dispatch_set_product_enabled(int product, int enabled)`，用 binding 自己的 `owner` 字段（`dispatch.cc:24`）遍历，不读 core |
| `call.cc` 的 `frame_live`（只要「是否 LIVE」） | 改读 `core/` 的 `tc_core_point_state`，不再要整份快照 |

**`facility_internal.h` 拆开，不进 `core/`。** 它现在把三件不相关的东西混在一处：
`tc_dispatch_invoke`（attach）、`tc_facility_frame_advance`/`tc_call_frame_ready`（lifecycle/invoke）、
产品/点快照（core）。**这个混杂本身就是两个环的成因。** 改成每目录一个内部头。

### 两处「解决不了就先不拆」

第四轮审查查出两条**既存双向依赖**：

| 环 | 证据 |
| --- | --- |
| `control ↔ lifecycle` | `ipc.cc:818,834` 调 `tc_facility_product_set_active`（在 lifecycle）、`ipc.cc:500` 调 `tc_facility_is_ready`；反向 `facility.cc:656,657,727` 调 `ipc_pipe_open`/`ipc_thread_start` |
| `attach → capture` | `dispatch.cc:6` include `capture.hh`，`dispatch.cc:253,290` 调 `agent_capture_note_*` |

处置：**这两处不硬拆**。`control/` 与 `lifecycle/` 保持现状的相互调用，`attach/` 直接调 `capture/`。
在依赖表里把它们记为「已批准的双向边」，写清为什么。

### 依赖方向（硬约束）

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

### 生成器路径必须同步改

`tools/gen_points.py:71-72` 硬编码输出 `native/agent/points_gen.c` / `thunks_gen.c`；
`tools/check_hooks.py:43,55` 读同一路径（`:17`、`:159` 只是注释）。
不改这两处，**下次「加一个点」会把生成物写回已删目录并复活它**——不报错，只是新点不生效。

## 四、验收工具

### `native/tools/check.py`

仿 `simplexc/tools/check.py`（`STEPS` 注册表 + `--list` / `--only` / `--json`）：

| 步 | 跑什么 | 关键细节 |
| --- | --- | --- |
| `build` | `cmake --build <dir>` | 捕获告警行，任何告警即失败 |
| `test` | 六个测试 | **六个都是 `EXCLUDE_FROM_ALL`**（`native/CMakeLists.txt:86,90,98,105,111,118`），必须逐个 `--target <name>` 构建再跑 |
| `gen` | 生成物未漂 | 见下 |
| `deps` | 依赖方向 | 见下 |
| `lint` | `gcc -fsyntax-only` 覆盖全部源文件 | |

**自验**：`check.py --self-test` 注入一个已知会失败的断言，确认非 0 退出。没有自验的检查器等于没有。

### `gen` 步要先修生成器

`tools/gen_points.py --check` **今天不验漂移**：`describe(table)` 之后 `if args.check: return 0`
（`gen_points.py:697-699`），只打印点表，不与磁盘文件比。

所以先修：`--check` 改成 render 到内存后与工作区文件逐字节比对，不一致即非 0 退出。

### `tools/check_deps.py`

扫 `#include` 建目录图，比对第三节的允许表，输出违规。

**自验**：拿现状跑，必须报出第三节列的三个环（`facility↔dispatch`、`facility↔call`、`control↔lifecycle`
——后两个记入已批准双向边后应不报）；注入一个假违规必须非 0 退出。

### md5 基线（已实测可用）

同一构建目录连编两次，`tc_agent.dll` / `probe_product.dll` / `dual_product.dll` 三个 md5 完全一致。
基线存 `native/tools/md5-baseline.txt`，入库。

## 五、迁移路径

**前置条件**：工作区那批驱动点改动（`frame.pump` 点、`call.c`/`facility.c` 改造、
重新生成的点表）**必须先落地**。落地判据：`check.py` 全绿 + 真机验收。

| 步 | 做什么 | 判据 |
| --- | --- | --- |
| -1 | 建 `check.py`；修 `gen_points.py --check` 让它真比对 | `--self-test` 通过；`--check` 在人为改一字节后非 0 |
| 0 | 升 C17 / C++23（`project()` 加 `CXX`） | `check.py` 全绿 |
| 1 | 拆四头：`facility.h` 去掉 `tc_facility_main`（**保留 `tc_invoke` 声明**）；新建 `facility_host.h`/`facility_wire.h`；`ipc.c` 改用帧头具名常量 | `check.py` 全绿 + **三个产物** md5 全部一致 |
| 2 | `facility.h` 加 `extern "C"`；新增 `facility.hh` + `facility.cc`；`TC_MAX_POINTS` 提到 `facility.h` | C++ 产品样例能编（新增 `cpp_product_probe.cc`）；C 样例产物不变 |
| 3 | 删 `tc_invoke` 实现；改两个测试（见第〇节） | `check.py` 全绿 + 协议层判据 |
| 4 | `core/` 落地（按第三节切法）+ 拆内部头 | `check.py` 全绿 + `deps` 无新违规 |
| 5 | 拆 `pump.c` 为 pump + worker | `check.py` 全绿 + worker 判据仍绿 |
| 6 | 设施内部 C→C++ 转写：`native/agent/` 原地把 `.c`→`.cc`、`.h`→`.hh`（**不搬目录**；`hook/` `forward/` 保持 C） | `check.py` 全绿 + 第七节两个静默失败被专项验证 |
| 7 | 目录重组：`native/agent/` → `native/facility/`，按第三节建 `include/` `core/` `attach/` 等；改生成器路径；`check_deps.py` 上线 | `check.py` 全绿 + `deps` 只剩已批准双向边 + `grep -rn "native/agent" tools/*.py` 只剩一处常量 |

### md5 判据的适用范围

| 改动类型 | md5 能否保 |
| --- | --- |
| 只挪声明、只改 include、只换 `#define`、加 `extern "C"` | **能保** |
| 改 `snprintf` 调用形态、把字面量换查表 | 必变 |
| 新增/删文件、转语言 | 必变 |

**第 1 步要求 md5 一致**（唯一一步纯搬家）；其余步骤不要求，靠 `check.py` 全绿。

### 回退

每步一个 commit，`git revert` 单步即可。第 7 步动文件最多，单独开分支。

## 六、真机验收清单

| 改动 | 真机验什么 | 怎么算过 |
| --- | --- | --- |
| 任何 hook 相关 | 注入后 `installed` 数、主菜单 `pump.ticks` 增长 | 两次 `status` 间隔 10 秒，`ticks` 增长且 `stalled=false` |
| 跨线程调用 | `agent_cli.py call sim.rotl --args 1,1` | 返回 `2` |

**`tc_loader --exe` 的路径必须用反斜杠。** 正斜杠会让工作目录静默降级为 NULL
（`loader.c:695` 只用 `strrchr(...,'\\')`），游戏启动即 fatal，而 loader 退出码仍是 0。

## 七、C++ 转写的两个静默失败（实测过）

第 6 步不是「改扩展名」那么轻。语法层面几乎没障碍（9 个文件只有 `call.c` 的 `goto` 跨初始化要改），
但有两处**能编过、跑起来才错**，必须在转写时专项验证：

### 7.1 产品表会消失（影响第 6、7 步）

`TC_PRODUCTS` 宏展开的 `tc_products` 在 C++ 下按 C++ 名字修饰产出，而 loader 用
`GetProcAddress("tc_products")` 按裸名找。结果：**产品表读不出来，启动报 `TC_START_PRODUCTS`**，
不是编译错误。

修法：宏里的两处导出声明保持 C 链接（`extern "C"`）。
**验证方式**：`objdump -p <产品dll> | grep tc_products` 必须是裸名；
或跑 `probe_product.dll` 注入，看 `products=` 非零。

### 7.2 整个 dll 可能一个符号都不剩（影响第 6 步）

`host.c:7` 的 `void* const tc_facility_host_anchor = (void*)&tc_facility_main;` 在 C++ 下
变成内部链接，`-O2` 下被优化器整个删掉——连带 `tc_facility_main` 都进不了导出表。

修法：给锚点加 `extern` 声明。**验证方式**：`-O2` 构建后
`objdump -p tc_agent.dll | grep tc_facility_main` 必须有输出；`check.py` 的 `build` 步默认
不是 `-O2`，所以这条要单独验。

## 八、范围边界

**已撤回的提议**：运行期加载产品、链式拦截、批量导入点表、产品侧虚函数基类。

**架构结论第 10 节的未讨论项**：契约版本号、`ready(ok)` 失败原因、`tc_log` 区分产品、
产品级配置、产品自停、`tc_claim_verb` 接线。这些**不是「不做」**，本轮也不处理；
遇到它们变成阻塞时停下来汇报，不要自行决定。
