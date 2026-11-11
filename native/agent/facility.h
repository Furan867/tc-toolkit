/* 产品层唯一依赖的接口面。改这个头 = 所有产品要重审。
 *
 * 只放"产品需要知道的"，不放实现。产品不该 include 点表、thunk、hook。
 */
#ifndef TC_FACILITY_H
#define TC_FACILITY_H

#include <stdint.h>

typedef enum {
    TC_OBSERVE = 1, /* 记录后照常执行原实现 */
    TC_REPLACE = 2, /* 不执行原实现，返回值由 handler 给 */
    TC_CALL    = 3, /* 由外部发起，走同一个 thunk */
} tc_capability;

typedef enum { TC_INT = 1, TC_PTR = 2 } tc_kind;

/* thunk 生成时校验，超了构建期报错。改这个数要重新生成所有 thunk。 */
#define TC_MAX_ARGS 16

/* 一次调用。handler 只通过下面的 tc_arg_* / tc_set_ret_* 访问它——
 * 结构体布局随 ABI 变，函数签名不变。 */
typedef struct tc_call tc_call;

/* 由 loader 写进 cfg 文件后转交，产品不猜这些值。 */
typedef struct {
    const char* pipe_name;
    const char* capture_root;
    const char* log_path;
    uint32_t    protocol_version;
} tc_config;

/* 启动。由 loader 在非 loader-lock 线程上远端调用，不在 DllMain 里。
 * reg 是产品的注册函数，设施在解析完点表后调它一次。 */
int tc_facility_start(const tc_config* cfg, int (*reg)(void));

typedef enum {
    TC_ATTACH_BADARG  = 0, /* 参数不合法：别名空 / cap 非法 / observe·replace 没给 handler */
    TC_ATTACH_UNKNOWN = 1, /* 点表里没有这个别名 */
    TC_ATTACH_PENDING = 2, /* 已登记，detour 还没装（启动期）或装不上（序言不符） */
    TC_ATTACH_LIVE    = 3, /* 已登记且 detour 已装，handler 会被调用 */
} tc_attach_result;

/* 注册永远发生在装 detour 之前（见 thunk_abi.h 上的时序），所以 tc_attach 正常只会
 * 回 TC_ATTACH_PENDING。“到底生没生效”要用 tc_attached 在启动完成后再问一次。 */
int tc_attach(const char* alias, tc_capability cap, void (*fn)(tc_call*));
int tc_attached(const char* alias);

/* 运行期开关。**disable ≠ 卸载**：入口字节还是那条 jmp，detour 照旧进设施，只是该点的
 * handler 不再被调用、调用透传给原实现（replace 点因此改回原实现的返回值）。
 * 真卸载（恢复入口字节 + 释放 trampoline，即 hook.h 的 forward_hook_disable）要求目标线程
 * 全部暂停，只能在注入窗口内做——运行期没有这个条件，spec §5 把能力集合固定在注册期。
 *
 * 返回值与 tc_attached 同一口径：
 *   3 = 已受理：点已交到 dispatch 就立即生效；还没交的（注册期、或启动时没装成）先记在状态表
 *       里，交表那一刻按它落地：“停用”不等于“能装”。
 *   1 = 点表里没这个别名；
 *   0 = 参数错（alias 空 / enabled 不是 0 和 1），或设施还没启动——点表未解析，此时写的位
 *       会被 tc_facility_start 的清表冲掉，不能假装写上去了。 */
int tc_point_set_enabled(const char* alias, int enabled);

/* 把**已装**的点逐个停用（翻启用位，不动入口字节）—— agent.stop 用它。停观测、不停服务：
 * IPC、pump、capture 环都照旧（所以帧点不在此列），停完还能用 points.enable 再打开。没装的点
 * 与 call 点跳过（它们没有入口被拦），循环里没有会失败的事，所以不回错误码。 */
void tc_facility_disable_all(void);

/* 只读状态面：IPC 的 status 响应按点表口径报「每个点现在什么状态」。
 *
 * 这是一张**快照**，不是句柄：hits 会一直涨、enabled 随时可能被 tc_point_set_enabled 翻掉，
 * 拿到的东西下一秒就可能过期。调用方只需保证自己拿着的是拷贝（函数把值写进 out），
 * 不需要也不应该保留 alias 以外的指针。 */
typedef struct {
    const char* alias;     /* 指向点表，不复制：别拿去改，也别在点表没了之后还用 */
    uint8_t     module;    /* tc_module */
    /* 谁接这个点（points.h 的 tc_point_kind）：TC_POINT_FRAME 是设施自己的机制，
     * 产品从没登记过它 —— 与 cap 是两回事，别拿 cap == 0 去猜是帧点。 */
    uint8_t     kind;
    uint8_t     cap;       /* 0 = 没产品注册；否则 TC_OBSERVE / TC_REPLACE / TC_CALL */
    uint8_t     installed; /* detour 真的装上了（call 点永远 0：它不装 detour） */
    uint8_t     enabled;   /* 运行期开关；停用的点仍在被拦，只是 handler 不进 */
    uint64_t    hits;      /* handler 真被执行过多少次（bypass / 没 handler 都不算） */
} tc_point_status;

/* 点表长度。**不依赖设施是否启动**：它读的是编译期点表（k_points_count），启动前后同值，
 * 所以 IPC 在启动前就能安全问一次并按它开数组。代价是启动前逐点的模块/能力/启用位都还是
 * 零值——那些位由 tc_facility_start 才填，不是这里在遮。 */
unsigned tc_point_count(void);

/* index >= tc_point_count() 回 1；out == NULL 回 1；成功回 0。 */
int tc_point_status_at(unsigned index, tc_point_status* out);

/* handler 内 */
void      tc_call_next(tc_call* c);        /* 走原实现，返回值写回 c */
void      tc_return_void(tc_call* c);      /* 不调原实现，直接返回 */
void      tc_set_ret_int(tc_call* c, long long v);
long long tc_arg_int(const tc_call* c, int i);
void*     tc_arg_ptr(const tc_call* c, int i);

/* call 能力：新建一次调用、填实参、执行。调用方负责 free。 */
tc_call* tc_call_new(const char* alias);
void     tc_call_set_int(tc_call* c, int i, long long v);
void     tc_call_set_ptr(tc_call* c, int i, void* p);
int      tc_call_invoke(tc_call* c);       /* 0 = 成功 */
/* invoke 之后读实测返回值；没 invoke 过、c 为空、或者点是 void，一律回 0。
 * 必须 free 之前读：返回值的存放处就在那个 tc_call 里（没有别的副本）。 */
uint64_t tc_call_ret(const tc_call* c);
void     tc_call_free(tc_call* c);

#endif /* TC_FACILITY_H */
