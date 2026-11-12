# 设计：游戏内 hook 基础设施

- 日期：2026-11-08 初稿；2026-11-11 按「产品模型」重写（第 3 稿）
- 状态：设计，待实现
- 范围：进程内 hook 设施的**能力、分层与产品模型**

## 0. 术语

| 词 | 含义 |
|---|---|
| **别名** | 给游戏函数起的稳定名字（`sim.preorder`）。游戏更新地址变，别名不变 |
| **点** | 一个可被接管的函数入口 = 别名 + 模块 + RVA + 序言 + 签名 |
| **点表** | 别名 → 点 的映射，**编译期生成**的常量（`points_gen.c`） |
| **序言**（prologue） | 函数入口前 N 字节机器码。hook 覆盖入口时，被覆盖的必须是完整指令，所以按指令边界取，长度 5~16 字节 |
| **thunk** | 按签名生成的小函数，把寄存器里的实参搬成数组交给设施，再把返回值写回。hook 的 jmp 目标就是它 |
| **trampoline** | 序言副本 + 跳回原函数 `+N`。`tc_call_next` 靠它执行「原实现」 |
| **能力** | 点被接管后的三种形态：`TC_OBSERVE` / `TC_REPLACE` / `TC_CALL` |
| **claim** | 产品在 `start` 里声明「我要接管这个点」。一个点只能被一个产品 claim |
| **产品** | 编译期声明的一份常量：名字、需要哪些子设施、要接管哪些点、自己的回调 |
| **pump** | **主线程**上的帧循环。游戏跑到保留的帧点时，设施在主线程跑一次 tick。也是「替游戏调函数」的唯一执行地 |
| **worker** | 设施的一条**后台线程**，串行执行 `tc_post` 的任务（写文件、慢操作）。与 pump 是两个独立队列 |
| **帧点** | 设施自留的点（`frame.tick`），每帧被游戏调用一次。pump 的驱动源，**产品不能 claim** |
| **seq / 水位** | 记录环里的序号。`first_seq`/`last_seq` 是最旧/最新一条的序号 |
| **active** | **产品级**启用位。热路径靠它决定「这个产品的 handler 还进不进」；点级状态在 `tc_point_state` 里，两者不是一回事 |
| **READY** | 设施级完成标志（`TC_FACILITY_READY`），表示 14 步走完；与产品状态 `TC_PRODUCT_*` 无关 |

## 1. 目标

给产品一条进入游戏进程的通道，让它能对任意函数点做三件事：观察、替换、调用。

「产品」不是 dll，而是**编译期声明的一份常量**。装配、初始化顺序、线程管理全部由设施负责。

## 2. 非目标

- 不做 mod 平台：没有跨 dll 的发现、依赖协商、资源替换、版本兼容。
- 不预设用途：设施不认识任何游戏函数名，只认别名。
- 不修改游戏 EXE。
- 运行期不能安装新点。

## 3. 分层

| 层 | 目录 | 知道什么 | 不知道什么 |
|---|---|---|---|
| **产品** | 顶层目录，如 `simplexc/` | 自己的业务、别名、`needs` | 地址、装配顺序、线程模型 |
| **设施** | `native/agent` | 点表、能力、产品表 | 任何游戏函数名 |
| **机制** | `native/hook` | 地址、序言字节、detour | 别名、产品、业务 |
| **目标** | 游戏进程 | 它自己的函数 | 入口被改成了 jmp |

依赖只向下，全部编译期静态链接。产品 `-ltc_facility`；设施静态库 `PUBLIC` 传递
`native_hook` / `native_forward`。

**一个进程只有一个设施实例**（第二个 dll 被 loader 探命名管道拒掉）。**一个 dll 可以有多个产品**。

`tc_product*` **作用域化的是「哪些 handler 属于我」**，不是「独占一份资源」——capture 环、
pump 队列、worker、IPC 管道都是进程级的（§15.4）。

## 4. 点表

点表是**生成出来的常量**（`native/agent/points_gen.c`），来源是符号表/导出表 + 手写签名表
（`tools/signatures.py`）。签名**不能自动获取**：`nm`/`objdump` 拿不到类型。

构建身份用 **PE 三元组**（`SizeOfImage`+`TimeDateStamp`+`CheckSum`）：生成时从 exe 头读，
启动时从内存映射头读，三项全等才算同一份构建，否则整体不装。

`kind` 区分「产品可 claim」与「设施自留」（`TC_POINT_FRAME`）。

## 5. 产品模型

设施是**宿主**，产品是**常量**。产品拿到的唯一句柄是 `tc_product*`，它是**静态令牌**
（`TC_PRODUCTS` 在产品的 TU 里展开），永不释放，停掉后仍可解引用。

**`TC_PRODUCTS` 必须满足三条**：

1. 在 dll 里**恰好出现一次**，位于**文件作用域**。
2. 它是设施认出这个 dll 的入口——loader 只远端调 `tc_facility_main`，由设施**在进程内**读
   `tc_products`（跨进程指针 loader 解引用不了）。
3. 它同时展开出 `DllMain`，所以**产品自己不能再写 `DllMain`**。

参数是**产品描述的地址**：`TC_PRODUCTS(&a, &b)`。

**`needs` 与「能力」是两回事**：

- `needs`（`TC_NEED_*`）说「我需要哪些子设施」。**只有三个值**，其余能力（`tc_post` /
  `tc_invoke` / `tc_log`）恒可用，不需要 `needs`：
  - `TC_NEED_CAPTURE` —— 记录环
  - `TC_NEED_FRAME` —— 每帧的 `tick`
  - `TC_NEED_IPC` —— 管道与 `tc_claim_verb`
- **能力**（`TC_OBSERVE`/`TC_REPLACE`/`TC_CALL`）说「这个点怎么被接管」，是 `tc_claim_point` 的参数。

**`needs` 不满足时**：产品标 `TC_PRODUCT_DISABLED`，`start` 不调，`ready(p, 0)` 仍调一次，
`products` 里显示 `disabled`。

**`ready(ok)` 的 `ok` 只算本产品**：本产品 claim 的所有点都 LIVE 才 `ok=1`；任何一个 `FAILED`
或产品本身 disabled 就是 `0`。别的产品失败不影响它。

## 6. 产品侧接口

`native/agent/facility.h` 是产品唯一的依赖。**下面就是它的目标内容**（已用 `gcc -std=c11 -Wall -Wextra -Werror -c` 编译验证）。
磁盘上那份仍是 v2 的 `tc_attach`/`tc_facility_start`，§16 重写后生效：

```c
#ifndef TC_FACILITY_H
#define TC_FACILITY_H

#include <stdint.h>
#include <windows.h>

typedef struct tc_product tc_product;
typedef struct tc_call tc_call;

typedef enum {
    TC_OBSERVE = 1,
    TC_REPLACE = 2,
    TC_CALL    = 3,
} tc_capability;

typedef enum {
    TC_STATE_NONE    = 0,
    TC_STATE_CLAIMED = 1,
    TC_STATE_LIVE    = 2,
    TC_STATE_FAILED  = 3,
} tc_point_state;

typedef enum {
    TC_PRODUCT_STARTING = 0,   /* 启动中，还没调 start */
    TC_PRODUCT_RUNNING  = 1,   /* start 成功，active 位为 1 */
    TC_PRODUCT_DISABLED = 2,   /* start 失败 / needs 不满足 / 被 disable */
} tc_product_state;

#define TC_NEED_CAPTURE (1u << 0)
#define TC_NEED_FRAME   (1u << 1)
#define TC_NEED_IPC     (1u << 2)

typedef struct {
    const char* cfg_path;
    unsigned    flags;
} tc_config;

typedef struct {
    const char* name;
    unsigned    needs;
    void*       user;                      /* 产品自用；descriptor 是 const，状态挂这里 */
    int  (*start)(tc_product*);
    void (*stop)(tc_product*);
    void (*tick)(tc_product*, uint64_t now_ms);
    void (*ready)(tc_product*, int ok);
} tc_product_desc;

/* 引用一次设施符号，防止静态库被链接器整块丢掉 */
int tc_facility_anchor(void);

#define TC_PRODUCTS(...)                                                           \
    static const tc_product_desc* const tc_products_arr_[] = { __VA_ARGS__, NULL }; \
    __declspec(dllexport) const tc_product_desc* const* tc_products(unsigned* n) {  \
        *n = (unsigned)(sizeof tc_products_arr_ / sizeof tc_products_arr_[0]) - 1u; \
        (void)tc_facility_anchor();                                                \
        return tc_products_arr_;                                                   \
    }                                                                              \
    BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID reserved) {              \
        (void)reserved;                                                             \
        if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h);            \
        return TRUE;                                                               \
    }

#define TC_PRODUCTS_NONE()                                                         \
    __declspec(dllexport) const tc_product_desc* const* tc_products(unsigned* n) {  \
        *n = 0u;                                                                   \
        (void)tc_facility_anchor();                                                \
        return NULL;                                                               \
    }                                                                              \
    BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID reserved) {              \
        (void)reserved;                                                             \
        if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h);            \
        return TRUE;                                                               \
    }

/* 启动结果。与 TC_ERR_* 不是一回事：那些是「产品调设施」的错误码，这些是「loader 问设施起来没有」。
   分开是因为失败原因属于不同层：PE 不匹配不可能是产品造成的。 */
typedef enum {
    TC_START_OK               = 0,
    TC_START_NO_CONFIG        = 1,  /* cfg 是 NULL */
    TC_START_ALREADY_STARTED  = 2,  /* 这个 dll 实例里已经起过 */
    TC_START_BUILD_MISMATCH   = 3,  /* PE 三元组不等：不是同一份 exe，整批不装 */
    TC_START_IPC              = 4,  /* 管道建不出来；一个 hook 都没装 */
    TC_START_PRODUCTS         = 5,  /* 产品表读不出来 */
    TC_START_BREADCRUMB       = 6,  /* 面包屑写不出来（Win32 错误码在 GetLastError） */
} tc_start_result;

__declspec(dllexport) int tc_facility_main(const tc_config* cfg);

int tc_claim_point(tc_product*, const char* alias, tc_capability, void (*fn)(tc_call*));
/* 把整环落盘到 <cfg 目录>/capture.jsonl（**整环截断重写**，不是追加——环是进程级单例，
   按产品过滤会让两个产品互相覆盖，所以只提供整体落盘）。 */
int tc_capture_flush(tc_product*);

/* 上面那个文件的完整路径（指针生命周期到进程结束）。产品**只读**：自己往里写会被下一次
   flush 的整环重写抹掉。 */
const char* tc_capture_path(tc_product*);

int tc_claim_verb (tc_product*, const char* verb, size_t reply_cap,
                   int (*fn)(const char* req, char* reply, size_t cap));

tc_point_state tc_point_state_of(tc_product*, const char* alias);

/* worker 线程。active 只在**入队时**判：已 disable 则返回 TC_ERR_PHASE 且 arg 不动
   （`start` 窗口内 active 视为 1，所以 start 里可以 post）；
   一旦返回 0 就保证 fn 跑且只跑一次，arg 由 fn 负责释放（所有权在入队时移交）。
   disable 不丢弃已入队的任务——stop 会等这条队列清空。 */
int tc_post  (tc_product*, void (*fn)(void*), void* arg);
/* 主线程或其它线程都行（worker 除外）。最终都在 pump 上执行；主线程 id 未知时也投 pump。 */
int tc_invoke(tc_product*, const char* alias, const uint64_t* args, unsigned nargs,
              unsigned timeout_ms, uint64_t* ret);

void        tc_call_next(tc_call*);
void        tc_return_void(tc_call*);
void        tc_set_ret_int(tc_call*, long long v);
long long   tc_arg_int(const tc_call*, int i);
void*       tc_arg_ptr(const tc_call*, int i);
uint64_t    tc_call_result(const tc_call*);
tc_product* tc_call_product(const tc_call*);   /* handler 里拿回自己的句柄 */
const char* tc_call_alias(const tc_call*);     /* 本次调用是哪个点 */

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void tc_log(tc_product*, const char* fmt, ...);

enum {
    TC_ERR_NONE = 0, TC_ERR_ARG, TC_ERR_PHASE, TC_ERR_UNKNOWN_ALIAS, TC_ERR_TAKEN,
    TC_ERR_QUEUE_FULL, TC_ERR_TIMEOUT, TC_ERR_NOT_CALLABLE, TC_ERR_BUSY,
};

#endif /* TC_FACILITY_H */
```

**三种能力的语义**：

| 能力 | handler 被调用时 | 调了 `tc_call_next` | 没调 |
|---|---|---|---|
| `TC_OBSERVE` | 记录前后各一条，再调 handler | 执行原实现，返回值写回 | **设施自动补调**原实现 |
| `TC_REPLACE` | 记录前后各一条，再调 handler | 执行原实现，返回值写回 | 不调原实现，返回值用 `tc_set_ret_int` |
| `TC_CALL` | 不装 detour、`fn` 传 NULL；只由 `tc_invoke` 发起 | 执行原实现，`tc_call_result` 可读 | —（没有 handler） |

`TC_OBSERVE` 下 `tc_call_next` 是**可选**的：想「先看参数再放行」就调，什么都不做也会自动放行。

**handler 的并发**：同一产品的 handler **可能被多个游戏线程同时进入**，产品自己加锁或
用原子量。

## 7. 启动流程（顺序是硬要求）

```
 1. 校验 PE 三元组；用 `GetWindowThreadProcessId` 记下游戏主线程 id
 2. 复制 cfg（loader 那块内存在调用返回后释放）
 3. capture_init                      ← 必须在任何 start 之前
 4. pump_init                        ← 建两条队列**并起 worker 线程**（第 6 步的 start 里
                                      允许 tc_post，所以不能晚于这里）
 5. ipc_pipe_open                     ← 只建管道，needs 判据要看它
    失败 → 一个 hook 都不装，返回错误。此时第二个 dll 注进来也会因为同样原因起不来，
           所以「两个设施都装 hook」不可能发生（§13）
 6. 遍历产品表：检查 needs；满足才调 start()      ← 产品的 claim 窗口
    · `start` 里**禁止调 `tc_invoke`**（detour 还没装、pump 还没起），返回 `TC_ERR_PHASE`
    · start 返回非 0（含 TC_ERR_TAKEN）：
      **整批撤销该产品本次已 claim 的点与 verb**，标 TC_PRODUCT_DISABLED，继续下一个。
      **不调它的 `stop`**：`stop` 只用于「曾经 start 成功、后来被 disable」的产品；
      它已入队的 `tc_post` 任务照常跑完（`arg` 由 `fn` 释放）
 7. 设施自绑帧点 frame.tick                       ← 设施自己的 claim 窗口
 8. claim 表冻结（此后任何 claim 返回 TC_ERR_PHASE）
 9. 逐点 forward_hook_install         ← 入口字节在这一步变成 jmp
    前置条件：全线程暂停（loader 保证）
10. 逐点 bind                         ← 把 install 吐出的 trampoline 交给 dispatch
11. 计算每个点的状态（LIVE / FAILED），写状态表
12. ipc_thread_start                ← 表已冻结（worker 第 4 步已起）
13. 设施升 `TC_FACILITY_READY`（未 disabled 的产品状态置 RUNNING）
14. 逐产品 ready(ok)；逐点落日志
```

第 9/10 不能反：`next`（trampoline）是 `forward_hook_install` 的**输出参数**。

## 8. 六条不变式

1. **claim 只在第 6、7 步**。之后表冻结；运行期唯一可变的是每产品的 `active` 位。
2. **`tc_product*` 静态令牌**，永不释放，停掉后仍可解引用。
3. **`stop` 分两段**：`product.disable` 立刻返回（只翻 `active`，不阻塞 IPC）；产品的 `stop`
   回调**延迟到该产品的在途计数归零之后**（设施每帧检查）。
   **在途 = 未返回的 handler + `tc_post` 队列里还没跑完的任务**。handler 的进出由 `dispatch.c`
   调 `tc_product_busy_enter/leave` 记（每产品一个计数，定义在 pump.c）。
   `active` **只在 `tc_post` 入队时**判：已 disable 就返回 `TC_ERR_PHASE`、`arg` 不动
   （**`start` 窗口内 `active` 视为 1**，所以 `start` 里可以 `tc_post`）；
   一旦入队成功就保证 `fn` 跑且只跑一次，`arg` 由 `fn` 释放。**disable 不丢弃已入队的任务**。
4. **`tick` 在游戏主线程**，`now_ms` = `GetTickCount64()` 毫秒；禁止阻塞；每帧每产品最多一次；
   顺序按产品表声明序。
5. **`tc_invoke` 的最终执行地是 pump（游戏主线程）**：主线程调用时直接同步执行，其他线程
   （包括 worker）投给 pump 并等 `timeout_ms`。
   主线程 id 在启动第 1 步用 `GetWindowThreadProcessId`（游戏主窗口的线程）取；帧点 handler 只做校验。
   **id 未知且调用者就是主线程时返回 `TC_ERR_PHASE`**（不自等），其他线程才投 pump 并等。
   **worker 任务里禁止调 `tc_invoke`**：worker 串行，任务等 pump 会把后续任务饿死到超时。
6. **claim 排他**：一个点只能一个产品 claim，第二个返回 `TC_ERR_TAKEN` 且只影响它自己。
   `tc_call_next` 恒为「执行原实现」。

## 9. 执行模型

表的最后一列是**代码最终跑在哪个线程**。

| 想做的事 | 用哪个 | 跑在哪个线程 |
|---|---|---|
| 接管函数 | `tc_claim_point`（在 `start` 里） | handler 在各游戏线程上被调 |
| 每帧算点东西 | `desc.tick`（`TC_NEED_FRAME`） | 游戏主线程（pump） |
| 写文件、慢操作 | `tc_post` | worker（串行，与 pump 独立） |
| 发起一次游戏调用 | `tc_invoke` | **最终在 pump（主线程）** |
| 自定义 IPC 命令 | `tc_claim_verb`（在 `start` 里） | 回调在 IPC 线程 |
| 记日志 | `tc_log` | 调用者线程（内部加锁） |

## 10. 观测与记录

- 每个被 claim 的点，设施在**调 handler 前后各记一条**（entry 记参数，exit 记返回值）。
  产品不写一行记录代码。
- 参数按 `min(copy_bytes, 8*argc)` 拷贝，不跟随指针。
- 有界环、丢最旧，`first_seq`/`last_seq`/`dropped`/`truncated` 可查。
- 落盘只在两个时点：`capture.flush`（显式请求）与进程退出；两次都是**整环截断重写文件**，
  **环本身不清空、水位不重置**（记录还在，重复 flush 得到同一批）。**`product.disable` 不落盘**——
  它只翻 `active` 位，不碰记录环。
- **帧点不写 capture**（每帧一条会刷爆环）。

## 11. IPC 协议 v3

- 每个状态点带 `product` 字段。`points.enable` 与 `product.enable` 都只是**翻产品级 `active` 位**，
  不 install、不碰 detour；区别是前者按点找到 owner、后者按产品名。
- 新增 `products`（列出产品与状态）、`product.disable <name>`、`product.enable <name>`、
  `capture.flush`。产品侧另有 `tc_capture_flush(p)` 做同样的事（不经过 IPC）。
- `product.enable` 的前提是**该产品的 `stop` 已跑完**（否则延迟到达的 `stop` 会拆掉刚重启的）。
- `agent.stop` 移除（全局停止不存在了）。
- 版本不符回 `protocol_mismatch`，不静默断连。

## 12. 沿用（已实现、真机验过）

| 部分 | 位置 | 说明 |
|---|---|---|
| 注入 | `native/loader` | `--exe` 挂起注入 / `--pid` 暂停线程注入；唯一写目标进程的地方 |
| hook 机制 | `native/hook` | 5 字节 rel32 → 近地址 stub → 绝对跳；trampoline 拷序言；`disable` 恢复入口字节 |
| 记录环 | `native/hook/ring.c` | 有界、丢最旧、可查水位 |
| 签名生成 | `tools/gen_points.py` | 符号表 + 手写签名表 → `points_gen.c` / `thunks_gen.c` |
| 调度 | `native/agent/dispatch.c` | 按签名生成 thunk、`tc_dispatch`、三种能力的分支 |

## 13. 失败与安全

- 同一进程已有设施 → loader 探管道拒绝注入，不碰目标进程。
- **设施自己起不来**（IPC 建不出来）→ 一个 hook 都不装。第二个 dll 注进来会因为同样原因
  也起不来，所以「两个设施同时装 hook」不可能发生——**不需要额外加命名对象**。
- 构建身份不匹配 → 整体不装。
- 单点装不上 → 该点标 `FAILED`，产品在 `ready(ok=0)` 里得知，其余照常。
- **handler 自身异常：不拦**。没有 VEH，拦下也无法安全续跑。定位手段是 capture 的 entry/exit 缺口。
- 面包屑：装点之后写一行，含真实装上的点名与数量。
- 任一点以 replace 模式启用时，跨会话性能结论不可比较。

## 14. 验收

1. `tools/gen_points.py` 一条命令打印全部点（别名、模块、RVA、序言、签名、`copy_bytes`）。
2. 缺签名的别名 → 生成器报错并指出是哪一条，不产出半张表。
3. `objdump -p <产品>.dll | grep -Ei "SendInput|SetForegroundWindow|ShowWindow|PostMessage"` 无输出。
4. `product.disable` 后不再有该产品的新调用，另一个产品不受影响（capture 环是共享的，不算）。
5. 两个产品各 claim 不同点，各自 `tick` 按声明序执行。
6. `tc_invoke` 在 handler 内、tick 内、IPC 线程内**串行**各调一次，都不超时。
7. **`tc_post` 的任务确实跑在非主线程**：任务里打印线程 id，与 `tick` 里打印的不同；
   两个任务按提交顺序执行（串行）。
8. **`stop` 确实延迟**：`product.disable` 立刻返回；在 handler 正在跑时 disable，
   `stop` 直到那次 handler 返回后的第一个 tick 才被调。
9. 产品 dll 里不出现任何游戏函数名（测试产品除外）。
10. 游戏更新后重跑生成器成功；把点表换进旧进程被 `build_mismatch` 拒绝。

## 15. 已知限制

1. **一个点只能一个产品**。抢不到的那个标 disabled，不连累别人。
2. **停掉的产品要等 `stop` 跑完才能 `product.enable`**；装失败的点不能事后启用。
3. **`stop` 回调要等一帧**：在途归零后的下一个 tick 才调；帧停了就不会来。
4. **capture 环、pump 队列、worker、IPC 管道是进程级单例**。按产品隔离的只有
   「哪些 handler 被调用」和「哪些 verb 归你」。
5. **装 hook 必须在全线程暂停的窗口内**（loader 保证），运行期不能装新点。
6. **`frame.tick` 保留给设施**，产品 claim 它会拿到 `TC_ERR_ARG`（按 `kind` 拒绝，不是被抢）。
7. **`g_busy` 是全进程单飞**：两个产品同时 `tc_invoke`，第二个拿 `TC_ERR_BUSY`。
8. **worker 里不能调 `tc_invoke`**（会与 pump 互等）。
9. **无符号表模块的非导出点**：字节扫描 + 人工确认的流程还没设计。

## 16. 实现清单

| 文件 | 改动 |
|---|---|
| `native/agent/facility.h` | **整份重写**（现在是 v2 的 `tc_attach` API，与 §6 冲突） |
| `native/CMakeLists.txt` | 新增 `add_library(tc_facility STATIC ...)` + `PUBLIC native_hook native_forward` + `PUBLIC` include；`tc_agent`/`probe_product`/三个测试 target 改成链库 |
| `native/agent/facility.c` | 重写 14 步；加 `tc_facility_anchor`；第 1 步取主线程 id，帧点 handler 只做校验 |
| `native/agent/agent.c` / `agent.h` | 入口从 `agent_start(const char*)` 变 `tc_facility_main(const tc_config*)` |
| `native/agent/dispatch.h` / `dispatch.c` | `tc_point_binding` 加 `owner`；状态分点级；加显式冻结 |
| `native/agent/call.h` / `call.c` | 结果槽**全进程单飞一条**（与 §15-7 一致；早稿写“按产品分”与 §15-7 矛盾，以 §15-7 为准）；主线程同步路径；`TC_ERR_BUSY` |
| `native/agent/pump.c` / `pump.h` | **pump 队列与 worker 队列是两个独立数组**。`tc_invoke` 的项出队时查 `active`（不是 active 就丢弃，因为投递方还在等结果，会收到 `TC_ERR_NOT_CALLABLE`）；`tc_post` 的项**入队时**已判过 `active`，队列里不再丢。**删 `g_gate` 及两个 enter/leave 声明**；新增 worker 线程与它自己的队列；**在途计数挂每产品**，由 `dispatch.c` 调 `tc_product_busy_enter/leave` 维护（实现在 pump.c） |
| `native/agent/capture.c` / `capture.h` | 记录加 `product` 字段（来自 `binding->owner`） |
| `native/agent/ipc.c` / `ipc.h` | 协议 v3；拆 `ipc_pipe_open` / `ipc_thread_start`；加 `products`/`product.disable`/`product.enable`/`capture.flush` |
| `native/loader/loader.c` | `--dll` 单独可用（自动找进程）；只知道远端调 `tc_facility_main`，产品表由设施在进程内读；传 `tc_config` |
| `libs/game_ipc.py` | `PROTOCOL_VERSION` 升 3；`OPS` 表加四个新命令 |
| `tools/agent_cli.py` | 加 `products` / `product.disable` / `product.enable` / `capture.flush` |
| `native/tests/*.c` | 三条测试改用新 API（`facility_probe.c` 尤其，它是验收样例） |
| `docs/notes/2026-11-08-hook-infra-gap-close.md` 的「做了什么」节 | 「在途闸门」那条冻结/记录 → 改成「已删除，改用在途计数」 |
