/* 产品层唯一依赖的接口面。改这个头 = 所有产品要重审。
 *
 * 只放产品需要知道的，不放实现：产品不该 include 点表、thunk、hook。
 */
#ifndef TC_FACILITY_H
#define TC_FACILITY_H

#include <stdint.h>

typedef enum {
    TC_OBSERVE = 1, /* handler 先跑，之后自动补调原实现（除非 handler 自己 tc_call_next 过或设了返回值） */
    TC_REPLACE = 2, /* handler 跑过就不再调原实现：返回值只由 handler 给（停用/没 handler 时由原实现顶上） */
    TC_CALL    = 3, /* 不装 detour：只由外部 tc_call_invoke 发起，走同一个 thunk */
} tc_capability;

typedef enum { TC_INT = 1, TC_PTR = 2 } tc_kind;

/* thunk 生成时校验，超了构建期报错。改这个数要重新生成所有 thunk。 */
#define TC_MAX_ARGS 16

/* 一次调用。handler 只能经下面的 tc_arg_* / tc_set_ret_* 访问它——结构体布局随 ABI 变，
 * 函数签名不变。handler 返回之后它就不再有效（栈上的），别存起来。 */
typedef struct tc_call tc_call;

/* 由 loader 写进 cfg 文件后转交，产品不猜这些值。 */
typedef struct {
    const char* pipe_name;
    const char* capture_root;
    const char* log_path;
    uint32_t    protocol_version;
} tc_config;

/* 启动。由 loader 在非 loader-lock 线程上远端调用，不在 DllMain 里。
 *
 * reg 是产品的注册函数：设施校验完点表、**装 detour 之前**调它一次（所以 reg 里看不到任何点
 * 生效，见 tc_attach）。reg 返回非 0 视为注册失败，一个 detour 都不装。
 *
 * 返回 0 = 起来了；非 0 = 起不来，码值与原因见 facility.c 的 tc_facility_result。还没装过
 * detour 的失败可以修好后重调（内部清表重来）；装过之后失败的不回退。 */
int tc_facility_start(const tc_config* cfg, int (*reg)(void));

typedef enum {
    TC_ATTACH_BADARG  = 0, /* 别名空 / cap 非法 / observe·replace 没给 handler / 设施还没启动 */
    TC_ATTACH_UNKNOWN = 1, /* 点表里没有这个别名 */
    TC_ATTACH_PENDING = 2, /* 已登记，detour 还没装（启动期）或装不上（序言不符） */
    TC_ATTACH_LIVE    = 3, /* 已登记且 detour 已装，handler 会被调用 */
} tc_attach_result;

/* 登记一个点。在产品注册期（tc_facility_start 的 reg() 里）调；返回 tc_attach_result 的一档。
 *
 * 注册永远发生在装 detour 之前，所以正常只会回 TC_ATTACH_PENDING——“到底生没生效”要用
 * tc_attached 在启动完成后再问一次。同一个点重复登记按最后一次生效；已经装上的点换 cap 回 0
 * （能力集合在启动后就固定了）。observe/replace 必须给非 NULL 的 fn，call 点忽略它。
 *
 * tc_attached：3 = 已登记且 detour 已装（handler 会被调），2 = 已登记但没生效（没装上 / 启动期），
 * 1 = 点表里没这个别名，0 = 参数错。 */
int tc_attach(const char* alias, tc_capability cap, void (*fn)(tc_call*));
int tc_attached(const char* alias);

/* 运行期开关。返回值与 tc_attached 同一口径：3 = 已受理，1 = 点表里没这个别名，
 * 0 = 参数错（alias 空 / enabled 不是 0 和 1），或设施还没启动——点表未解析，此时写的位会被
 * tc_facility_start 的清表冲掉，不能假装写上去了。
 *
 * 点已交到 dispatch 就立即生效；还没交的（注册期、或启动时没装成）先记在状态表里，交表那一刻
 * 按它落地：“停用”不等于“能装”。
 *
 * **disable ≠ 卸载**：入口字节还是那条 jmp，detour 照旧进设施，只是该点的 handler 不再被调用、
 * 调用透传给原实现（replace 点因此改回原实现的返回值）。真卸载（恢复入口字节 + 释放
 * trampoline，即 hook.h 的 forward_hook_disable）要求目标线程全部暂停，只能在注入窗口内做——
 * 运行期没有这个条件，spec §5 把能力集合固定在注册期。 */
int tc_point_set_enabled(const char* alias, int enabled);

/* 把**已装**的点逐个停用（翻启用位，不动入口字节）—— agent.stop 用它。没有返回值：循环里
 * 没有会失败的事。
 *
 * 停观测、不停服务：IPC、pump、capture 环都照旧，所以帧点不在此列；没装的点与 call 点也跳过
 * （它们没有入口被拦）。停完还能用 tc_point_set_enabled 再打开。 */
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

/* 读一个点的状态。index >= tc_point_count() 回 1，out == NULL 回 1，成功回 0。
 * hits 是 dispatch 那边的计数（只数 handler 真跑了），不是「这个点被调了几次」。 */
int tc_point_status_at(unsigned index, tc_point_status* out);

/* handler 内可用的那一组：只能在 tc_dispatch 调进来的 handler 里叫（读写的是当前这次调用的
 * 上下文），handler 返回后 c 就失效。
 *
 * tc_call_next 与 tc_return_void 互斥地表达「这次调用怎么办」：前者执行原实现并把它的返回值
 * 写进 c（一次调用里调第二次不再执行），后者放弃原实现、返回值 0、之后不再补调。
 *
 * tc_set_ret_int 只是把返回值填上（replace 点靠它）；但 handler 一旦自己动过返回值，observe 点
 * 就不再补调原实现 —— 想「改点东西但照常执行」就在 handler 里显式调 tc_call_next。 */
void      tc_call_next(tc_call* c);
void      tc_return_void(tc_call* c);
void      tc_set_ret_int(tc_call* c, long long v);
long long tc_arg_int(const tc_call* c, int i); /* i 越界（i < 0 或 >= argc）回 0 */
void*     tc_arg_ptr(const tc_call* c, int i); /* i 越界回 NULL */

/* call 能力：外部按别名发起一次真实调用。**谁 new 谁 free**（结构体与实参缓冲是同一块）。
 *
 * tc_call_new 在别名不存在、或签名不可用时回 NULL —— 它不会造一个「调用时才发现不行」的句柄。
 * tc_call_set_int / set_ptr 越界或 c 为 NULL 是空操作；实参默认全 0，只填关心的那几个。 */
tc_call* tc_call_new(const char* alias);
void     tc_call_set_int(tc_call* c, int i, long long v);
void     tc_call_set_ptr(tc_call* c, int i, void* p);
/* 0 = 调过了（tc_call_ret 有效）；1 = c 为 NULL；2 = 这个点没有原入口（没登记 / 模块没加载 /
 * 序言不符没装上）。**只能在游戏主线程调**（见 dispatch.h）。 */
int      tc_call_invoke(tc_call* c);
/* invoke 之后读实测返回值；没 invoke 过、c 为空、或者点是 void，一律回 0。
 * 必须 free 之前读：返回值的存放处就在那个 tc_call 里（没有别的副本）。 */
uint64_t tc_call_ret(const tc_call* c);
void     tc_call_free(tc_call* c);

#endif /* TC_FACILITY_H */
