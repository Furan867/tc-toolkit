/* 产品接口：一个头一个读者 —— 这个头只给**产品**，宿主/loader 看 facility_host.h、
   外部程序看 facility_wire.h。三者混在一起时，产品侧能看见「启动设施」这种它不该有的能力。 */
#ifndef TC_FACILITY_H
#define TC_FACILITY_H

#include <stdint.h>
#include <windows.h>

/* 产品头同时被 C 与 C++ include。C++ 下不给链接名，18 个 API 在产品 dll 里全是 undefined
   reference（实测）。只包声明不够 —— `TC_PRODUCTS` 展开在自己 TU 的顶层，位置在本头的
   `}` 之外，所以那两处定义靠下面的 TC_LINKAGE_C_BEGIN/END 自己包。 */
#ifdef __cplusplus
extern "C" {
#endif

/* 只给 TC_PRODUCTS / TC_PRODUCTS_NONE 用：宏体现在把整个体（`tc_products`、`DllMain`）括进
   `extern "C"`。缺了它 `tc_products` 被 C++ 修饰成 `_Z...`，loader 的
   GetProcAddress("tc_products") 拿到 NULL，启动当场报 TC_START_PRODUCTS（实测，且不报编译错）。 */
#ifdef __cplusplus
#define TC_LINKAGE_C_BEGIN extern "C" {
#define TC_LINKAGE_C_END   }
#else
#define TC_LINKAGE_C_BEGIN
#define TC_LINKAGE_C_END
#endif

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

/* 点表容量，也是产品侧 thunk 槽表的大小（facility.hh）—— 槽表必须开在这个数上：一条 claim
   占一个槽，而 claim 的天花板就是点表能装多少点。第 7 步会挪进 tc_capacity.h。 */
#define TC_MAX_POINTS 64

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
    TC_LINKAGE_C_BEGIN                                                             \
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
    }                                                                              \
    TC_LINKAGE_C_END

#define TC_PRODUCTS_NONE()                                                         \
    TC_LINKAGE_C_BEGIN                                                             \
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
    }                                                                              \
    TC_LINKAGE_C_END

/* 启动入口与它的参数结构、返回码在 `facility_host.h`：那是宿主/loader 的事，产品不启动设施。 */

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
   自己”是死锁，代价比“启动极早期拒绝一次 invoke”大得多。

   注：这个能力整体要下架（调用游戏函数只走外部协议）。它连同实现与两个测试一起在第 3 步删；
   本步只搬头，声明因此原样留着。 */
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

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TC_FACILITY_H */
