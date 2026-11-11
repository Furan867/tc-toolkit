# 设计：游戏内 hook 基础设施

- 日期：2026-11-08 初稿，2026-11-10 整体重写（第二版，已按审查意见修订）
- 状态：设计，尚未实现
- 范围：进程内 hook 设施的**能力与分层**。替换什么、为了什么，由使用它的产品决定。

## 1. 目标

给产品一条进入游戏进程的通道，让产品能对任意函数点做三件事：观察、替换、调用。

点由数据描述，清单随需要增长：加一个点 = 别名表加一条；设施代码不动，但可能多生成一个 thunk（见 §4）。

## 2. 非目标

- 不做 mod 平台：没有包管理、资源替换、UI SDK、多方共存的能力协商。
- 不预设用途：设施不认识 `preorder`、`generate_source`、`compile`，只认别名。
- 不修改游戏 EXE。
- 第一版只支持整数与指针参数、整数与 void 返回；浮点、结构体按值传递**明确不支持**（报错拒绝，不猜）。

## 3. 分层

三层，依赖只向下，全部编译期静态链接。

| 层 | 目录 | 产物 | 认识什么 | 不认识什么 |
|---|---|---|---|---|
| 产品 | 顶层目录，如 `simplexc/` | 一个 dll | 自己的业务 | 机制细节、别名怎么定位 |
| 设施 | `native/agent` | 静态库 | 别名、能力、签名 | 任何函数名、任何业务 |
| 机制 | `native/hook` | 静态库 | 地址、序言字节、detour | 别名、能力、业务 |

`native/forward` 不在机制层：它是 compile 转发的机制，只被 `compile` 产品用（另有一个 sha 助手被设施借用，应搬走）。**跨 dll 转发也是一种形态**：`compile.dll` 代理就是「壳 = 产品，机制 = forward」，将来代理 `game_engine` 走同一条路。

dll 由产品编，三层一起进：

```text
<产品>.dll
├── 产品层   DllMain / tc_register / handler
├── 设施层   native/agent（静态库）
└── 机制层   native/hook（静态库）
```

唯一的反向调用：启动时把 `tc_register` 交给设施。设施不按名字找产品、不加载任何外部模块。

**一个进程只允许一个设施实例。** 设施启动时创建进程级命名互斥量 `Local\tc_facility_<pid>`，
已存在就拒绝启动、一个点都不装；loader 注入前也预检同一个名字，存在就不注入。原因是实测：
两个都带设施的 dll 注进同一进程后 `pump.ticks` 从 1800 次/秒飙到 24 万次/秒、UI 失去响应。
这件事必须在源头拦——两个 dll 各有自己的静态变量，互相看不见，只有进程级命名对象拦得住。

## 4. 点、签名与点表

**点** = 游戏进程里一个可被拦截的地址。**稳定别名**是点的身份，跨游戏版本不变。

**点的三种数据，三种来源，别混：**

| 数据 | 来源 | 可自动化 |
|---|---|---|
| 别名 ↔ 定位（模块 + RVA） | `nm`（COFF 符号）/ 导出表 / 字节扫描 | 前两种自动，第三种人工确认 |
| 序言字节与长度 | `objdump -d` 按指令边界取 | 自动 |
| **签名**（参数与返回值的 kind/宽度） | **手写签名表**，按别名索引 | **不能自动**，必须人工核实 |

签名必须人工，是因为 `nm`/`objdump` 都拿不到类型信息。签名表 `tools/signatures.py`（数据表，不是逻辑）每条：

```python
"sim.preorder": dict(args=[PTR, PTR, PTR, PTR, PTR, PTR, PTR, PTR], ret=VOID, copy_bytes=64)
```

生成器 `tools/gen_points.py` 的职责：把三类数据合起来，校验**每个别名都有签名**，产出：

1. `native/agent/points_gen.c` —— 点表常量，含 `alias`、`module`、`rva`、`prologue`、`prologue_len`、`sig`、`copy_bytes`、`game_build_id`。
2. `native/agent/thunks_gen.c` —— **按签名生成 thunk**。

**为什么必须有 thunk：** 要把参数装进 `tc_call`、把返回值放回寄存器，就得知道每个参数走 RCX/RDX/R8/R9 还是栈。这件事只能按签名生成代码，光生成数据常量不够。同签名的点共用一个 thunk：

```c
/* 生成物，示意：8 个指针参数、void 返回 */
TC_THUNK(8ptr_void) {
    tc_call c = { .point = p, .args = {a1..a8} };
    p->handler(&c);
}
```

所以「加一个点」的真实成本是：别名表加一条 + 确认签名；**如果这个签名此前没出现过**，重编会多生成一个 thunk。设施代码仍然不动。

**构建身份：** 点表带生成时的 `game_build_id`。设施启动时整体校验当前进程的构建 id，不匹配就**一个点都不装**并报告 `build_mismatch`——不能只靠「序言对不上就跳过一个点」，那会让半个设施在跑而没人知道。

**游戏更新后：** 重跑生成器 → 重编 dll。别名不动，只换底下这层。对不上就明确失败（非零退出码 + 说清是哪个别名的哪一项对不上），不回退到模糊匹配。

## 5. 能力

一个点挂**一条 handler + 一个模式**（不是三种 handler）：

- **observe**：记录参数与返回值，然后照常执行原实现。
- **replace**：不执行原实现，返回值由 handler 给。
- **call**：由外部发起一次调用，走同一个 thunk，`tc_call_next` 执行原实现。

记录由设施统一做，handler 不参与——所以 `replace` 的点也有记录，替换前后可以对比。

**能力集合在启动注册期固定**：装/停 detour 要求目标线程已暂停，运行时不具备这个条件。运行时只允许 `enable` / `disable`（翻启用位，不动入口字节）。

## 6. 接口

产品侧唯一依赖，`native/agent/facility.h`：

```c
typedef struct tc_call tc_call;
typedef enum { TC_OBSERVE, TC_REPLACE, TC_CALL } tc_capability;
typedef enum { TC_INT, TC_PTR } tc_kind;

typedef struct {
    const char* pipe_name;     /* 由 loader 写进 cfg 文件，产品不猜 */
    const char* capture_root;
    const char* log_path;
    uint32_t    protocol_version;
} tc_config;

/* 启动：由 loader 在非 loader-lock 线程上远端调用 */
int  tc_facility_start(const tc_config* cfg, int (*reg)(void));

int  tc_attach(const char* alias, tc_capability cap, void (*fn)(tc_call*));
int  tc_attached(const char* alias);        /* 3 = 已装，2 = 无 handler，1 = 点不存在 */

/* handler 内 */
void      tc_call_next(tc_call* c);
void      tc_return_void(tc_call* c);
void      tc_set_ret_int(tc_call* c, long long v);
long long tc_arg_int(const tc_call* c, int i);
void*     tc_arg_ptr(const tc_call* c, int i);

/* call 能力：新建一次调用并执行 */
tc_call*  tc_call_new(const char* alias);
void      tc_call_set_int(tc_call* c, int i, long long v);
void      tc_call_set_ptr(tc_call* c, int i, void* p);
int       tc_call_invoke(tc_call* c);       /* 0 = 成功 */
```

`tc_attach` 的返回值必须被产品处理：它返回非 0 就表示这个点没装上。设施侧另存一份逐点状态供 IPC 查询，不静默降级。

机制侧 `native/hook/hook.h` 保持不变。注意它的 `forward_hook_disable` 是**恢复入口字节并释放 trampoline**，只能在注入窗口内（全线程暂停时）用；运行时的 `disable` 是设施那层的启用位，不是它。

## 7. 时序

1. loader 注入 dll → `DllMain` 只存 `HINSTANCE`、`DisableThreadLibraryCalls`、清全局。**不在 `DllMain` 里读文件、建线程、取锁**——那时在 loader lock 下。
2. loader 在目标进程里新建线程（或复用注入线程），远端调导出的 `tc_facility_start(cfg, &tc_register)`。
3. 设施校验构建身份 → 解析点表 → 建「别名 → handler」表。
4. 设施调 `tc_register()`，产品在里面 `tc_attach`。
5. **注册完成后**才对表里的点装 detour——先注册后装，中间不会出现「点已被拦但没 handler」的窗口。
6. 游戏执行到点 → thunk 触发 → 设施装 `tc_call`、统一记录 → 调 handler。
7. handler 可 `tc_call_next` 走 trampoline 执行原函数。
8. 设施把返回值放进返回寄存器，回到游戏。
9. Python 侧经 IPC 查状态、读记录、enable/disable（不在调用链上）。

## 8. 观察记录

- 每条：`seq`、`tid`、`qpc`、`alias`、`args`（按点表的 `copy_bytes` 拷贝）、`ret`、`truncated`。
- `copy_bytes` 由签名表给，生成器写进点表；不给就用签名算出的最小字节数。
- 回调内立即拷贝定长前缀，不保存调用方指针。
- 有界环形缓冲，满时丢最旧；`first_seq`/`last_seq`/`dropped` 可查。
- 落盘 `jsonl`，批量写，不在回调里做 I/O。

## 9. 沿用与要改

**沿用**（已实现、真机验过）：

| 部分 | 位置 | 说明 |
|---|---|---|
| 注入 | `native/loader` | `--exe` 挂起注入 / `--pid` 暂停线程注入；唯一写目标进程的地方。注入后按**导出名**远端调启动函数（名字改由本设计指定） |
| hook 机制 | `native/hook` | 5 字节 rel32 → 近地址 stub → 绝对跳；trampoline 拷 prologue；`disable` 恢复入口字节 |
| 记录环 | `native/hook/ring.c` | 有界、丢最旧、可查水位 |
| 主线程泵 | `native/agent/pump.c` | 单飞 + 在途闸门 + 停摆判据。**帧来源必须变成点表里的普通别名**（如 `frame.tick`），设施不许出现游戏函数名 |
| IPC | `native/agent/ipc.c` | 命名管道、仅当前用户 DACL、校验客户端 |
| Python 侧 | `libs/game_ipc.py` | 只做帧与超时 |

**要改**（形状，不是机制）：

- `native/agent/call.c` —— 按函数名找 `sim_do`、签名写死在 C 里，整段删掉，换成 §6 的通用 `call`。
- `native/agent/hooks.c` —— 现在是四个观察 detour + 一个 call 桩，全删，换成 thunk + handler 表。
- `native/agent/capture.c` —— `args` 恒 `[]`、`result` 恒 `null`，改成按点表真实记录。
- `native/agent/ipc.c` —— 里面还有七个游戏函数名（`kKnownTargets`）、`sim_do` 专用分支、状态体直接吐 `targets`/`prologue`/`hookable`/`call_allowed`。状态协议要改成「别名 + 模式 + 命中数 + 记录水位」，不再有业务词。
- `native/agent/profile.c` 与运行时画像 JSON —— 被编译期点表取代，删。

## 10. 失败与安全

- 同一进程已有设施在跑 → 第二个实例拒绝启动（`TC_FACILITY_ERR_STARTED`），loader 侧直接不注入。
- 构建身份不匹配 → 整体不装，报 `build_mismatch`。
- 单个点装不上（序言不符、地址解析失败）→ 该点不装，其余照常，逐点状态可见。
- **handler 自身异常：不拦。** agent 侧没有 VEH（全仓只有 `backend/simplexc.c` 有），而拦下来也无法安全续跑。定位手段是 capture 的 entry/exit 缺口——entry 有、exit 没，就说明崩在哪个点。这是实现时实测后改的：为一行日志引入 TLS + 全局 VEH 不划算。
- 面包屑：装点之后写一行，含真实装上的点名与数量；写失败就关掉已装的点（只翻启用位）再返回错误。
- `<产品>.dll` 的导入表不得含 `SendInput`、`SetForegroundWindow`、`ShowWindow`、`PostMessage`。
- 任一点以 replace 模式启用时，跨会话性能结论不可比较；状态里必须能看出谁在 replace。

## 11. 验收

1. `tools/gen_points.py` 一条命令打印全部点（别名、模块、RVA、序言、签名、`copy_bytes`）。
2. 缺签名的别名 → 生成器报错并指出是哪一条，不产出半张表。
3. `objdump -p <产品>.dll | grep -Ei "SendInput|SetForegroundWindow|ShowWindow|PostMessage"` 无输出。
4. `observe` 一个点，capture 里出现真实参数值与返回值（当前是 `args: []`、`result: null`）。
5. `replace` 一个点，游戏行为改变，且前后两次记录能对比出差异。
6. 同时 `replace` 两个点，互不影响。
7. 产品 dll 里不出现任何游戏函数名——函数名只存在于点表。**验收用的测试产品除外**（`native/tests/facility_probe.c` 里的 `sim.preorder` 是它自己选的别名，不是设施的一部分）。
8. 游戏更新后重跑生成器：构建 id 变了但仍然生成成功；把点表换进旧进程应被 `build_mismatch` 拒绝。

## 12. 未定

- 无符号表模块（`game_engine.dll` 只有导出目录）里非导出点的定位：字节扫描 + 人工确认的流程还没设计。
- 同一 dll 里多个产品共用设施时的隔离；目前假设一个 dll 一个产品。
- `copy_bytes` 对输出缓冲参数（如 `generate_source` 那种）怎么表达：现在只能声明「拷贝前 N 字节」，拿不到缓冲区长度。
