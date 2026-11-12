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

/* dll 卸载前由宏展开的 DllMain 调一次。不调的话进程退出时 capture 环里最后那批记录
   永远不会落盘：§10 只给了两个落盘时点，另一个是 capture.flush，而退出前没人会去敲 IPC。 */
void tc_facility_detach(void);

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
        else if (reason == DLL_PROCESS_DETACH) tc_facility_detach();               \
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
        else if (reason == DLL_PROCESS_DETACH) tc_facility_detach();               \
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
/* 主线程或其它线程都行（worker 除外）。最终都在 pump 上执行。
   主线程 id 未知时**一律**回 TC_ERR_PHASE：那时分不出调用者是不是主线程，而“投进队列，然后自己等
   自己”是死锁，代价比“启动极早期拒绝一次 invoke”大得多。 */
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
