/* 产品层唯一依赖的接口面：只放产品需要知道的，产品不该 include 点表、thunk、hook。
   改这个头 = 所有产品要重审。 */
#ifndef TC_FACILITY_H
#define TC_FACILITY_H

#include <stdint.h>

typedef enum {
    TC_OBSERVE = 1, /* handler 先跑，之后自动补调原实现（除非 handler 自己 next 过或设了返回值） */
    TC_REPLACE = 2, /* handler 跑过就不再调原实现，返回值只由它给（停用/没 handler 时原实现顶上） */
    TC_CALL    = 3, /* 不装 detour：只由外部 tc_call_invoke 发起，走同一个 thunk */
} tc_capability;

typedef enum { TC_INT = 1, TC_PTR = 2 } tc_kind;

/* thunk 生成时校验，超了构建期报错。改这个数要重新生成所有 thunk。 */
#define TC_MAX_ARGS 16

/* 一次调用。结构体布局随 ABI 变，handler 只能经 tc_arg_* / tc_set_ret_* 访问。handler
   返回后它就失效（在栈上），别存到 handler 之外。 */
typedef struct tc_call tc_call;

/* 由 loader 写进 cfg 文件后转交，产品不猜这些值。 */
typedef struct {
    const char* pipe_name;
    const char* capture_root;
    const char* log_path;
    uint32_t    protocol_version;
} tc_config;

/**
 * @brief 启动设施。
 *
 * @param cfg 由 loader 填好，`log_path` 不能为 NULL。
 * @param reg 产品注册函数；返回非 0 视为注册失败，一个 detour 都不装。
 * @return 0 = 起来了；非 0 = 起不来，码值与原因见 facility.c 的 tc_facility_result。
 * @note 由 loader 在非 loader-lock 线程上远端调用，不在 DllMain 里。点表校验在 reg() 之前、装
 *       detour 在 reg() 之后，所以 reg 里看不到任何点生效。还没装过 detour 的失败可以修好后重调
 *       （内部清表重来）；装过 detour 之后失败的不回退。
 */
int tc_facility_start(const tc_config* cfg, int (*reg)(void));

typedef enum {
    TC_ATTACH_BADARG  = 0, /* 别名空 / cap 非法 / observe·replace 没给 handler / 设施还没启动 */
    TC_ATTACH_UNKNOWN = 1, /* 点表里没有这个别名 */
    TC_ATTACH_PENDING = 2, /* 已登记，detour 还没装（启动期）或装不上（序言不符） */
    TC_ATTACH_LIVE    = 3, /* 已登记且 detour 已装，handler 会被调用 */
} tc_attach_result;

/**
 * @brief 登记一个点。
 *
 * @param alias 点表里的稳定别名，不能为 NULL。
 * @param cap   接管方式，决定 handler 何时被调用。
 * @param fn    handler；cap 为 TC_CALL 时忽略，其余不能为 NULL。
 * @return tc_attach_result 的一档：正常是 PENDING，生效与否用 tc_attached 再问。
 * @note 注册期（tc_facility_start 的 reg() 里）调，此时 detour 还没装，所以点表校验通过也只是
 *       登记。重复登记按最后一次；已装上的点换 cap 回 0（能力集合在启动后就固定了）。
 */
int tc_attach(const char* alias, tc_capability cap, void (*fn)(tc_call*));

/**
 * @brief 问一个点现在是否真生效。
 *
 * @param alias 点表里的别名，不能为 NULL。
 * @return tc_attach_result 的一档：只有 LIVE 算生效，PENDING 涵盖「没人登记」「登记了没装上」和
 *         「启动期还没装」。
 * @note 启动完成后问；启动期问到的必然是 PENDING。
 */
int tc_attached(const char* alias);

/**
 * @brief 运行期开关一个点。
 *
 * @param alias   点表里的别名，不能为 NULL。
 * @param enabled 只能是 0 和 1。
 * @return tc_attach_result 的一档：3 = 已受理；0 也涵盖设施还没启动——点表未解析，此时写的位会被
 *         tc_facility_start 的清表冲掉。
 * @warning disable ≠ 卸载：入口字节还是那条 jmp，detour 照旧进设施，只是 handler 不再被调用、调用
 *          透传给原实现（replace 点因此改回原实现的返回值）。真卸载（forward_hook_disable）要求
 *          目标线程全部暂停，运行期没有这个条件。
 */
int tc_point_set_enabled(const char* alias, int enabled);

/**
 * @brief 把已装的点逐个停用。
 *
 * @note 只翻启用位，不动入口字节；agent.stop 用它。停观测、不停服务：IPC、pump、capture 环都
 *       照旧，所以帧点、没装的点与 call 点都跳过。停完还能用 tc_point_set_enabled 再打开。
 */
void tc_facility_disable_all(void);

/* 一次读取的快照，不是句柄：hits 会一直涨、enabled 随时可能被 tc_point_set_enabled 翻掉，
   拿到的值下一秒就过期。函数把值写进 out，调用方只拿到拷贝。 */
typedef struct {
    const char* alias;     /* 指向点表，不复制：别拿去改，也别在点表没了之后还用 */
    uint8_t     module;    /* tc_module */
    /* 谁接这个点（tc_point_kind）：帧点是设施自己的机制，产品从没登记过它——与 cap 是两
       回事，别拿 cap == 0 去猜是帧点。 */
    uint8_t     kind;
    uint8_t     cap;       /* 0 = 没产品注册；否则 TC_OBSERVE / TC_REPLACE / TC_CALL */
    uint8_t     installed; /* detour 真的装上了（call 点永远 0：它不装 detour） */
    uint8_t     enabled;   /* 运行期开关；停用的点仍在被拦，只是 handler 不进 */
    uint64_t    hits;      /* handler 真被执行过多少次（bypass / 没 handler 都不算） */
} tc_point_status;

/**
 * @brief 点表长度。
 *
 * @return 编译期点表长度，启动前后同值，IPC 启动前就能问一次并按它开数组。
 * @note 启动前逐点的模块/能力/启用位还是零值——那些位由 tc_facility_start 才填。
 */
unsigned tc_point_count(void);

/**
 * @brief 读一个点的状态快照。
 *
 * @param out 接收者，不能为 NULL。
 * @return 0 = 成功；1 = out 为 NULL，或 index >= tc_point_count()。
 */
int tc_point_status_at(unsigned index, tc_point_status* out);

/* 下面这一组只能在 tc_dispatch 调进来的 handler 里用：读写的是当前这次调用的上下文。 */

/** @brief 执行原实现，并把它的返回值写进 c。
 *  @note 一次调用里调第二次不再执行。 */
void      tc_call_next(tc_call* c);
/** @brief 放弃原实现、返回值 0，之后不再补调。 */
void      tc_return_void(tc_call* c);
/** @brief 填返回值。
 *  @note replace 点靠它；handler 一动过返回值，observe 点就不再补调原实现。 */
void      tc_set_ret_int(tc_call* c, long long v);
/** @brief 第 i 个整数实参；i 越界（i < 0 或 >= argc）回 0。 */
long long tc_arg_int(const tc_call* c, int i);
/** @brief 第 i 个指针实参；i 越界回 NULL。 */
void*     tc_arg_ptr(const tc_call* c, int i);

/**
 * @brief 按别名造一个调用句柄。
 *
 * @return NULL = 别名不存在或签名不可用（不会造一个「调用时才发现不行」的句柄）。
 * @note 谁 new 谁 free：结构体与实参缓冲是同一块。
 */
tc_call* tc_call_new(const char* alias);

/** @brief 填第 i 个整数实参；越界或 c 为 NULL 是空操作。实参默认全 0。 */
void     tc_call_set_int(tc_call* c, int i, long long v);
/** @brief 填第 i 个指针实参；越界或 c 为 NULL 是空操作。 */
void     tc_call_set_ptr(tc_call* c, int i, void* p);

/**
 * @brief 发起这次调用。
 *
 * @return 0 = 调过了（tc_call_ret 有效）；1 = c 为 NULL；2 = 这个点没有原入口（没登记 / 模块没加载
 *         / 序言不符没装上）。
 * @warning 只能在游戏主线程调。
 */
int      tc_call_invoke(tc_call* c);

/**
 * @brief 读 invoke 的实测返回值。
 *
 * @return 没 invoke 过、c 为空、或者点是 void，一律回 0。
 * @warning 必须在 tc_call_free 之前读：返回值的存放处就在那个 tc_call 里，没有别的副本。
 */
uint64_t tc_call_ret(const tc_call* c);

/** @brief 释放 tc_call_new 造的句柄。 */
void     tc_call_free(tc_call* c);

#endif /* TC_FACILITY_H */
