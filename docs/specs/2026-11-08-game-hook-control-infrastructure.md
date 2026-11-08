# 设计：游戏内 hook / 控制基础设施

- 日期：2026-11-08
- 状态：**v2，核心已落地（loader/agent/forward/IPC/hook/pump/call）；拓扑与 guard 仍不在范围**
- 范围：只做加载、hook、游戏线程执行、原始观察和底层调用。拓扑模型、liveness/guard pass、编译器优化不在本文。
- 相关：`docs/specs/2026-11-05-toolkit-architecture.md`。

## 1. 目标

给外部工具提供一条**不抢前台、不猜地址、可停用**的进程内通道：

1. 把 agent 加载进游戏进程；加载失败不装任何 hook。
2. 安装/停用 hook，并安全转发原实现。
3. 把外部请求排到游戏主线程执行，区分“未开始 / 执行中 / 超时 / 完成”。
4. 原始记录游戏函数调用；capture 只保存拷贝，不保存失效指针。
5. 提供底层调用原语：`sim_do`、`send_command`、`load_schematic` 等；不解释拓扑。
6. 明确报告部署、版本、能力状态，不静默降级。

## 2. 非目标

- 不建电路拓扑模型，不做依赖图。
- 不做动态未选中分析、惰性计算、guard 生成。
- 不改 `simplexc` codegen/IR。
- 不修改游戏 EXE。
- 不把“任意写内存 / 任意地址调用”当成控制 API；控制只经 agent 的已核实 target 表。
- 不用 `game_engine.dll` 代理，除非启动器路线在 G0 被证伪。

## 3. 术语

- **agent**：加载进游戏进程的 native DLL；目录名 `native/agent/` 是占位，G0 后定稿。
- **loader**：把 agent 注入游戏的 host exe；`native/loader/`。
- **hook**：替换目标函数入口，保存 trampoline，调用前后可记录或转发。
- **pump**：游戏主线程上每帧执行的队列泵；必须在 G0 实测存在。
- **原始 capture**：函数名、参数拷贝、返回、线程、时间、序号；不解析成组件/导线。

## 4. 目录与依赖

```text
native/
  forward/     转发机制：原实现查找、日志、路径、SHA（跨产品；simplexc 的编译壳也用它）
  hook/        inline hook 机制：RVA/trampoline/序言校验/capture ring（只服务 agent）
  compile/     现有 compile.dll 转发壳；不加载 agent，不改成 bootstrap
  loader/      新增：启动/attach 注入 host exe；唯一允许 WriteProcessMemory / CreateRemoteThread 的地方
  agent/       新增：游戏业务壳；target 表、pump 挂点、capture 策略、IPC
libs/
  game_ipc.py  新增：transport；只做帧、管道、超时、错误码
  tc_common.py 现有：游戏目录、版本画像
  paths.py     现有：tmp/ 与 data/ 路径；新增 agent 捕获根
  winmem.py    现有：只读进程/内存原语，保持“不写内存、不附加调试器”
```

依赖：

```text
native/loader -> 只有 Win32
native/agent  -> native/forward + native/hook + Win32
native/compile-> native/forward（保持现状）
libs/game_ipc -> 标准库
```

`native/forward/` 与 `native/hook/` 都不放 `compile`、`simplexc`、`preorder`、`tmp/` / `data/` 的业务名字，
**target 表**一律放 agent。`forward.c` 与 `hook.c`/`ring.c` 代码零交集（互不 include），所以是两个库
而不是一个：`forward.c` 被 simplexc 的编译壳复用，`hook.c`/`ring.c` 只给 agent 用。

构建归属：**每个机制库在自己目录里定义一次**——`native/forward/CMakeLists.txt` 定义
`native_forward`（只有 `forward.c`），`native/hook/CMakeLists.txt` 定义 `native_hook`
（`hook.c` + `ring.c`）。两份都只设 target 属性，不写 `project()`、不写目录级 `set()`，
因为它们各自被两个 configure 引入：

- `native/CMakeLists.txt`：`add_subdirectory(forward)` + `add_subdirectory(hook)`，再定义
  `tc_agent`（链两者）、`tc_loader`、离线测试目标（链 `native_hook`）。
- `simplexc/CMakeLists.txt`：
  `add_subdirectory("${SIMPLEXC_ROOT}/native/forward" "${SIMPLEXC_BUILD}/native-forward")`
  （binary dir 必须显式给，否则生成物落进源码树），自己的 compile 壳只链 `native_forward`。

**不给 simplexc 引入 `native_hook`**：hook/ring 只服务 agent，编进 `compile_hook.dll` 会让一个
暂停中的产品替它背 Win32 依赖。判据：`compile_hook.dll` 里不得出现 `forward_hook_*` /
`forward_ring_*` 符号；拆库前后该 dll 的 sha 必须相同（证明只是定义搬家）。

`simplexc/tools/check.py` 的构建步骤要覆盖 native 侧的 target。`native/README.md` 同步改成
“每个 shell 各有一个 `DllMain`”（前半段那句旧说法一起删）。

## 5. 加载

### 5.1 首选：loader 注入

- 游戏未运行：`CreateProcess(SUSPENDED)` → 注入 agent → `ResumeThread`。
- 游戏已运行：暂停目标线程 → 注入 → 恢复。
- 不替换 `game_engine.dll`，不生成大量导出转发，不抢前台。
- `native/loader/` 是 **`native/` 侧**唯一允许写目标进程/改线程上下文的地方；`libs/winmem.py` 保持只读。现有 `services/simctl._publish()` 是历史例外，v1 不改它；agent 控制类与 `simctl` 必须显式二选一（见 §12）。
- 安装/回滚/恢复入口一律在全线程暂停且 RIP 不在 patch 区间时进行。attach 路径要暂停全部线程，`agent_start` 和首批 hook 完成后再 `ResumeThread`；不能在游戏线程还在跑函数体时写 prologue。

G0 必须先验证：Steam 启动路径下 loader 能否成为父进程（或接受 attach 注入），以及 overlay/时长/云存档是否正常。未验证前不承诺“Steam 直接启动也能自动注入”。

### 5.2 不选的路线

- `game_engine.dll` 代理：加载最早，但导出表维护成本最高；仅在 loader 路线不可行时重新评估。
- `compile.dll` 拉起 agent：改动小，但把 compile 服务生命周期和 agent 绑在一起，且加载时机依赖编译模块；默认不做。

### 5.3 初始化契约

`DllMain` 只做：

- 保存 `HINSTANCE`；
- `DisableThreadLibraryCalls`；
- 清零全局状态。

禁止在 `DllMain` 里 `LoadLibrary`、`GetProcAddress`、创建/等待线程、文件 I/O、取锁。

初始化由导出函数触发：

```c
int agent_start(const AgentConfig* cfg);  /* loader 在 LoadLibrary 返回后调用 */
void agent_stop(void);                    /* 停用，不 FreeLibrary */
```

`AgentConfig` 包含捕获根、管道名、画像路径、日志路径；agent 不自己猜 `tmp/` / `data/`。

## 6. Agent

```text
agent_start     校验画像；未知则一个 hook 都不装
profile         exe / game_engine / compile_real 的 PE 元组；与 Python 侧交叉校验
hook manager    target 白名单；安装/停用/转发；失败回滚
pump            主线程队列；G0 验证前不启用控制
call bridge     只调用 target 表内、签名已核实的函数
raw capture     回调内拷贝；有界；dropped/truncated 可查
ipc server      命名管道；安全边界；请求分发
capabilities    逐 target 的 ok/unavailable/unsupported
```

### 6.1 Target 表

`hook.install` 和 `call` 都只接受**名字**，不接受数值地址。每个 target 记录：

```text
name, RVA, 签名, 调用线程, 参数个数/宽度, 是否允许 hook, 是否允许 call, prologue_bytes
```

RVA 表按画像分文件：`compat/agent_profiles/<profile_id>.json`；画像不匹配就 `unsupported`，不回落。`hook.install` / `call` 只接受表内名字，不接受数值地址；名字、参数个数、线程、画像任一不符 → 明确错误码。第一批候选：`parse_state`、`preorder`、`jit`、`sim_do`、`send_command`、`load_schematic`；签名未核实前只能“记录调用”，不能“调用”。

### 6.2 Hook 机制

- patch 前比对本画像记录的 `prologue_bytes`；不符 → `hook_unavailable`，不按“能搬移”硬上；
- 扫描模块内分支，确认没有跳到被覆盖区间；
- prologue 必须由画像保证**可原样搬移**（不含 RIP 相对寻址/相对分支）；机制层不做运行时反汇编，
  不满足就 `hook_unavailable`；
- target 入口用 5 字节 rel32 跳到近地址 stub，stub 再用绝对间接跳转到 detour；trampoline
  原样拷贝 prologue 后接绝对间接跳回 `target+prologue_len`，不占用原函数返回值寄存器；
- target 到近地址 stub 必须落在 ±2 GB；否则 `hook_unavailable`，不做 14 字节入口改写；
- 任一条件不满足 → `hook_unavailable{target, reason}`，不硬上；
- 停用优先用 **disarm**：回调里置原子标志后直接跳原实现；进程存活期间不恢复入口字节；
- 卸载/恢复入口只作为后续能力，必须全线程暂停、检查 RIP 不在 patch 区间，再恢复；v1 不做 `FreeLibrary`。

### 6.3 Pump

- 控制类调用必须在游戏主线程执行；pump 挂点必须 G0 实测：每帧必调、频率足够、最小化/失焦仍调用、无其它分支跳进被改写区。
- 找不到 pump → 控制类返回 `pump_missing`，不退回抢前台/发键。
- pump 单飞：同一时刻最多一条桥调用；桥调用期间新请求排队，不嵌套。
- 场景重建、`preorder` 在途时，pump 只排队不执行：`preorder` 的 detour 进入时置在途标志、
  返回时清，pump tick 见到在途标志就不消费队列（只保持队列，不动它）。
- pump 停摆判据：连续 **500 ms** 没有 tick → `pump_stalled`，不让调用方吃泛化超时。

### 6.4 原始 capture

- `native/forward/` 只提供 ring 数据结构和写入口；**丢弃策略、批量、落盘、字段解释归 agent**，forward 不落盘。
- 回调内**立即拷贝**声明过的定长前缀；不保存调用方指针。
- 每 target 定义 `copy_bytes` 上限和总预算；超预算记 `truncated` 并计数。
- 跨线程 seq = `(tid, 单调计数)` + QPC；只保证时间戳，不保证全局全序。
- ring 满时丢最旧，`status` / `capture.read` 报 `first_seq`、`last_seq`、`dropped`。
- 捕获根：`tmp/agent/<pid>_<starttime>/`。`agent.pipe` 与该目录由 `libs/paths.py` 唯一解析、loader 注入；`capture.jsonl` 每行 `{seq,tid,qpc,target,phase,args,result,truncated}`。**不写 `tmp/hook`、`manifest.tsv`、`hook.log`，也不调用 `forward_purge_captures()`。**

### 6.5 控制调用

- 只暴露 target 表内的动作：`sim_do`、`send_command`、`load_schematic`、`load_level`。
- 调用语义由上层解释；agent 不判断“该不该切电路”。
- 超时语义：
  - 尚未被 pump 取走：可取消，`not_started`；
  - 已被取走：`executing`，只能 `poll(request_id)`，禁止重发；
  - 完成/失败：带终态。
- 长阻塞调用（`load_*`、`send_command(3)`）不设调用方短超时，只设“无进展超时”。
- 重入：hook 回调内禁止等 IPC/等队列；桥调用内再进 pump 直接返回。

## 7. IPC

命名管道，名字带 PID + 进程启动时间，避免 PID 复用。**发现规则**：loader 在 `tmp/agent/<pid>_<starttime>/agent.pipe` 写管道名，客户端用 `libs/paths.py` 读这一处；管道用 `Local\` 命名空间。第一版单 owner；第二个客户端返回 `busy`，断线释放。

安全：

- 只允许当前用户、当前会话；
- `PIPE_REJECT_REMOTE_CLIENTS`；
- 显式 DACL；
- 服务端校验客户端 PID/SID/session；
- 客户端用 `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` 校验服务端；
- `hello` 帧 body（字段名即协议，改任一字段都要升 `protocol_version`）：

  ```json
  {"ok": true, "protocol_version": 1, "max_frame": 65536,
   "agent_sha": "<64 hex>", "agent_build_time": 1794139458,
   "game_pid": 1234, "game_start_time": 1794139458,
   "profile_id": "<64 hex>", "state": "loaded|partial|unsupported"}
  ```

- 版本不兼容**不是断连**：回 `{"status":"error","error":"protocol_mismatch","payload":{"expected":1,"got":N}}`
  之后再关闭连接，客户端据此区分“版本不对”与“连不上”。

帧：

```text
[4B total_len][1B version][1B op][2B flags][4B request_id][payload]
```

- payload 编码：JSON；`max_frame` 有上限；
- length 含头总长；不一致直接断连；
- 请求 id 唯一；响应回带同一 id；
- 超时/断线/未加载/能力缺失是不同错误码；
- 响应统一带 `phase: not_started|executing|done|failed` 和 `progress{stage,seq}`；长调用的无进展超时按 `progress` 判定；
- 收发作 overlapped，`ERROR_BROKEN_PIPE` 回到 accept，不卡死。

第一版 op：

```text
hello
ping
status
hook.install / hook.disable
capture.read
call               target 必须是表内名字
call.poll          request_id；取 phase/progress/终态
call.cancel        只对 not_started 生效
agent.stop         停用，不卸载
```

## 8. `libs/game_ipc.py`

只做 transport：

- 连接/重连、发帧、收帧、按 id 匹配；
- 帧长度校验、上限、超时；
- 管道关闭/超时/对端拒绝 → transport 错误码；
- 不 import `simctl`，不认识游戏函数名、状态名、拓扑。

```python
r = client.request("ping", {})
# {"id": 1, "status": "ok", "payload": {"pid": 1234, "agent": "..."}}

r = client.request("call", {"target": "sim_do", "args": [1, 0]})
# transport 成功或 transport 错误；参数语义由上层负责
```

## 9. 画像、部署与状态

画像唯一来源：进程内 `Turing Complete.exe`、`game_engine.dll`、`compile_real.dll` 的 `{SizeOfImage, TimeDateStamp, CheckSum}` 元组。`game_profile_id = sha256(三元组 + 排序)`；`compat/agent_profiles/<id>.json` 由 Python 侧生成，经 `AgentConfig` 传入。Python 从磁盘算同一元组并交叉校验；`game_fingerprint()` 只是转发层自检，**不作为画像**；`game_build_id` 只作旁证。

状态分三层，不混用：

```text
进程 state: absent | loaded | partial | unsupported
逐 target:  ok | unavailable | unsupported
error:      agent_init_failed | agent_unresponsive | stale_agent | pump_missing | pump_stalled | protocol_mismatch | busy | timeout
```

`loaded` 只表示 agent 启动成功；是否全 ok 看逐 target。`status` 回带 agent 自身文件 sha 和构建时间，供 stale 判定。

三层各自由谁产出，别混：

- `absent`：**客户端**产出——目标进程不在、或装载器没留下 `agent.pipe`、或那个 pipe 指向已退出的进程。
- `loaded` / `partial` / `unsupported`：agent 的 `status` 产出；`unsupported` 只表示“画像未知，一个 hook 都没装”。
- 逐 target 的 `unsupported`：画像匹配但**表里没有**这个 target，与 `unavailable`（表里有、这次装不上）不是一回事。

- 画像未知：不装 hook，返回 `unsupported`。
- 半部署：`partial`，逐 target 报缺失。
- 连不上：客户端区分“未开始 / 初始化失败 / 卡死 / 管道忙”，不统一叫 `absent`。
- agent 不写 `hook.log`；若将来必须写，先在 `libs/hook_log.py` 登记事件并同步消费者。

## 10. 失败与安全

- init 失败只保证“不返回 FALSE、不装 hook”；不承诺绝对不影响游戏启动。
- 每个 hook/桥调用只包自己的 VEH；作用域外 `CONTINUE_SEARCH`，不与 compile 壳的 VEH 抢。
- 面包屑：装 hook **之后**写一行 `agent_start pid= tid= profile= targets= reason= hooks=`，`hooks` 是
  真实装上的数量（装之前只能算画像，写不出这个数）；装之前的失败用 `reason=` 记，两种情形都要能归因。
  面包屑写失败时要 disarm 已装的 hook 再返回错误 —— 否则「加载失败不装任何 hook」（§5.3）就成了空话。
- 任何 hook 启用时，freq/hotspot 的跨会话性能结论不作比较；`status.hooks_active` 必须可见。
- agent DLL 导入表不得含 `SendInput`、`SetForegroundWindow`、`ShowWindow`、`PostMessage`。

## 11. 验收

### G0：加载与 pump 可行性

- Steam 启动/attach 注入各一条；失败时明确拒绝，不静默改路线。
- pump 挂点：RVA、每帧次数、单次代价、最小化/失焦行为、无分支跳进 patch 区。
- 注入失败/画像不匹配：游戏仍启动，agent 不装 hook。

### G1：基础设施

- 离线：帧编解码、version、超时、断线、重连、`busy`、未知 target、参数个数错误、队列满 gap。
- 真机：`ping/status`；`compile` 捕获与同会话 reference 产物 sha 一致；`preorder` 只记录、不改变产物；`call sim_do` 无焦点运行/停止；`hook.disable` 后 capture 停止，游戏继续运行。
- 静态：导入表无前台/按键 API。
- 状态表逐项构造，未知画像一个 hook 都不装。

## 12. 暂不做

- 拓扑模型、组件/导线/条件边；
- liveness、guard、惰性计算；
- 两次 store 的删除、状态布局缩减；
- 自动适配新游戏版本；
- `agent` 硬卸载 / `FreeLibrary`；
- `services` 层的权威控制服务（本设计只做底层；`simctl` 暂保持现状；agent 控制类只在显式开关下启用，不与 `simctl` 默认路径混跑）。

## 13. 开放问题

1. Steam 启动路径能否让 loader 成为父进程；attach 注入的最低权限。
2. pump 挂点的最终函数与状态点。
3. `parse_state` / `preorder` / `jit` / 桥目标的签名、线程、参数宽度。
4. 目标 prologue 可搬移性与分支检查结果。
5. 管道多客户端是否永远单 owner，还是后续支持请求级复用。
6. `disable` 后是否需要在退出时恢复入口；v1 默认不恢复。
