/* dual_product：一个 dll 里两个产品（alpha / beta），验 spec §14 第 4、5、7、8 条。
 *
 * 这四条全是「两个产品之间互不干扰」，单产品探针（facility_probe.c）证明不了：
 *   4. disable 掉一个，另一个照跑（tick / handler / 任务都还出得来）
 *   5. 两个产品各 claim 不同的点，tick 按产品表声明序（alpha 先）
 *   7. tc_post 的任务跑在非主线程，且按提交顺序串行（submit 与 run 两个序号对得上）
 *   8. disable 之后 stop 会晚到（stop 行的 now_ms 落在 disable 之后的帧上）
 *
 * 为什么挑 sim.rotl / sim.max：两个都是纯函数（无 call、无内存写、无栈帧），接管与 tc_invoke
 * 都不改游戏状态，于是验收读的日志就是唯一的副作用。签名出处是 tools/signatures.py 里那两条，
 * 与 native/agent/thunks_gen.c 的 thunk 一一对应。
 *
 * 判据去哪看：所有行都进 <cfg 目录>/facility.log。tc_log 不认 tc_product*，所以每行自带
 * product= 字段——去掉它，两份产品的行就分不开了。
 */
#include "facility.h"

#include <windows.h>

#include <stdint.h>

#define ALPHA_POINT "sim.rotl"
/* beta 原本 claim `sim.max`（`max__...Zsave95mongerZcommon...`）：那是个存档数据模型的工具函数，
   实测按 Ctrl+S 也不被调，命中数纹风不动 —— §14-4 需要一个「游戏会反复自己调」的点。
   `sim.do` 是仿真主循环里逐个元件调的，才能在 disable 前后看出 handler 停没停。 */
#define BETA_POINT  "sim.parse_state"

/* §14-6 只需要「handler 里确实能调通」，而 rotl 在热路径上：每次命中都等一次 pump
   （timeout 上限 1000ms）会把游戏拖慢到看不清别的行，所以只调前几次。 */
#define ALPHA_INVOKE_TIMES 3

/* 每个产品一份实例，字段全按产品分开计数——共用一份计数器就看不出「这些序号是谁的」 */
typedef struct {
    const char*     name;
    const char*     point;
    tc_product*     self;      /* start 给的静态令牌，tc_log 需要它 */
    volatile LONG64 task_run;  /* 任务真跑起来时才自增 */
} dual_state;

static dual_state g_alpha = { .name = "alpha", .point = ALPHA_POINT };
static dual_state g_beta  = { .name = "beta",  .point = BETA_POINT  };

/* 只属于 alpha 的计数：tc_invoke 打到第几次 */
static volatile LONG64 g_alpha_invokes;
static volatile LONG64 g_beta_invokes;

typedef struct {
    dual_state* state;
    unsigned    submit; /* 提交次序：同一产品里先 1 后 2 */
} dual_task_arg;

/* worker 线程上跑。run 在任务体里自增，只有和 submit 并排看才能判「跨任务是否按提交顺序」：
   1→2 是串行有序，2 先出来就是乱序。 */
static void dual_task(void* arg) {
    dual_task_arg* t = (dual_task_arg*)arg;
    dual_state*    st = t->state;
    const LONG64   run = InterlockedIncrement64(&st->task_run);
    tc_log(st->self, "dual task product=%s thread=%lu submit=%u run=%lld now=%llu\n", st->name,
           (unsigned long)GetCurrentThreadId(), t->submit, (long long)run,
           (unsigned long long)GetTickCount64());
    HeapFree(GetProcessHeap(), 0, t); /* arg 的所有权在入队那一刻就移交给了 fn */
}

static void dual_post_two(tc_product* me, dual_state* st) {
    for (unsigned submit = 1; submit <= 2; ++submit) {
        dual_task_arg* arg = (dual_task_arg*)HeapAlloc(GetProcessHeap(), 0, sizeof *arg);
        if (arg == NULL) {
            tc_log(me, "dual post product=%s submit=%u rc=%d alloc_failed\n", st->name, submit,
                   TC_ERR_QUEUE_FULL);
            continue;
        }
        arg->state  = st;
        arg->submit = submit;
        const int rc = tc_post(me, dual_task, arg);
        tc_log(me, "dual post product=%s submit=%u rc=%d\n", st->name, submit, rc);
        /* 入队失败＝fn 不会跑，所有权还在产品手里；成功之后由 dual_task 释放 */
        if (rc != TC_ERR_NONE) HeapFree(GetProcessHeap(), 0, arg);
    }
}

/* rotl 的签名是 (i64 x, i32 n) = 把 x 循环左移 n 位（计数占 4 字节）。实参取 (1,1) 是为了
   得到一个人眼可认的值：结果必是 2；不是 2 就说明 thunk 搬错了槽位。 */
static void alpha_on_rotl(tc_call* c) {
    tc_product* me = tc_call_product(c);
    /* 先用游戏真正的实参跑原实现：下面的 tc_invoke 可能要等 pump，等完再写回返回值，
       游戏看到的就是几帧之前的答案。 */
    tc_call_next(c);

    const long long x = tc_arg_int(c, 0);
    const long long n = tc_arg_int(c, 1);

    const LONG64 seen = InterlockedIncrement64(&g_alpha_invokes);
    if (seen > ALPHA_INVOKE_TIMES) {
        tc_log(me, "dual handler product=alpha point=%s x=%lld n=%lld next=%llu\n",
               tc_call_alias(c), x, n, (unsigned long long)tc_call_result(c));
        return;
    }

    /* 调自己 claim 的点：tc_invoke 走 trampoline（原实现），不再进本 handler，所以不会自递归 */
    const uint64_t args[2] = {1u, 1u};
    uint64_t       ret = 0;
    const int      rc = tc_invoke(me, ALPHA_POINT, args, 2, 1000, &ret);
    tc_log(me, "dual handler product=alpha point=%s x=%lld n=%lld next=%llu invoke#%lld rc=%d "
               "ret=%llu\n",
           tc_call_alias(c), x, n, (unsigned long long)tc_call_result(c), (long long)seen, rc,
           (unsigned long long)ret);
}

/* sim.parse_state 的签名是 (ptr, i32, i32, ptr) -> void：v2 真机时注入后立刻就出现命中，
   不像 sim.do / sim.max 那样依赖“用户恰巧做某个操作”，才适合反复验 disable 隔离。 */
static void beta_on_parse_state(tc_call* c) {
    tc_call_next(c);
    const LONG64 n = InterlockedIncrement64(&g_beta_invokes);
    if (n % 512 != 0) return;
    tc_log(tc_call_product(c),
           "dual handler product=beta point=%s p0=%p i1=%lld i2=%lld p3=%p seen=%lld\n",
           tc_call_alias(c), tc_arg_ptr(c, 0), tc_arg_int(c, 1), tc_arg_int(c, 2),
           tc_arg_ptr(c, 3), (long long)n);
}

/* 每帧一行太恐怖：实测跑 70 分钟把 facility.log 写成 900 MB。要降采样，但**必须整帧降**
   —— §14-5 判的是「同一次 tick 里两个产品的先后」，所以两个产品共用同一个计数器。 */
static volatile LONG64 g_tick_frames;

static void dual_tick(tc_product* me, const dual_state* st, uint64_t now_ms) {
    if (InterlockedIncrement64(&g_tick_frames) % 64 != 0) return;
    tc_log(me, "dual tick product=%s thread=%lu now=%llu\n", st->name,
           (unsigned long)GetCurrentThreadId(), (unsigned long long)now_ms);
}

static void dual_ready(tc_product* me, const dual_state* st, int ok) {
    tc_log(me, "dual ready product=%s ok=%d point=%s state=%d thread=%lu\n", st->name, ok,
           st->point, (int)tc_point_state_of(me, st->point), (unsigned long)GetCurrentThreadId());
}

/* §14-8 只看得见时间戳：disable 是 IPC 请求（立刻返回），stop 由 pump 在下一帧才调，
   所以这行必须带 now_ms，和 tick 行对齐着读。 */
static void dual_stop(tc_product* me, const dual_state* st) {
    tc_log(me, "dual stop product=%s thread=%lu now=%llu\n", st->name,
           (unsigned long)GetCurrentThreadId(), (unsigned long long)GetTickCount64());
}

static int dual_start_claim(tc_product* me, dual_state* st, void (*fn)(tc_call*)) {
    st->self = me;
    const int rc = tc_claim_point(me, st->point, TC_OBSERVE, fn);
    tc_log(me, "dual start product=%s claim %s=%d\n", st->name, st->point, rc);
    /* claim 失败说明本产品证明不了别的了，交给设施标 disabled 比带着半张表继续跑更清楚 */
    if (rc != TC_ERR_NONE) return rc;
    dual_post_two(me, st);
    return TC_ERR_NONE;
}

static int alpha_start(tc_product* me) { return dual_start_claim(me, &g_alpha, alpha_on_rotl); }

static void alpha_tick(tc_product* me, uint64_t now_ms) { dual_tick(me, &g_alpha, now_ms); }
static void beta_tick(tc_product* me, uint64_t now_ms) { dual_tick(me, &g_beta, now_ms); }

static void alpha_ready(tc_product* me, int ok) { dual_ready(me, &g_alpha, ok); }
static void beta_ready(tc_product* me, int ok) { dual_ready(me, &g_beta, ok); }

static void alpha_stop(tc_product* me) { dual_stop(me, &g_alpha); }
static void beta_stop(tc_product* me) { dual_stop(me, &g_beta); }

/* 故意先 claim 一个不存在的别名。facility.c 的判据顺序是 product_of → 参数检查 → 阶段检查 →
   point_index() → 未知别名返回 TC_ERR_UNKNOWN_ALIAS，而 g_points 的写入全在那个返回点之后，
   所以「失败一次」不会留下半条 claim，beta 记下 rc 继续 start 是安全的。
   参数里 fn 必须非 NULL：TC_OBSERVE 下 fn==NULL 先撞上 TC_ERR_ARG，走不到别名查找。 */
static int beta_start(tc_product* me) {
    const int rc_bad = tc_claim_point(me, "no.such.point", TC_OBSERVE, beta_on_parse_state);
    tc_log(me, "dual start product=beta claim no.such.point=%d expect=%d\n", rc_bad,
           TC_ERR_UNKNOWN_ALIAS);
    return dual_start_claim(me, &g_beta, beta_on_parse_state);
}

static const tc_product_desc desc_alpha = {
    .name  = "alpha",
    .needs = TC_NEED_FRAME,
    .start = alpha_start,
    .stop  = alpha_stop,
    .tick  = alpha_tick,
    .ready = alpha_ready,
};

static const tc_product_desc desc_beta = {
    .name  = "beta",
    .needs = TC_NEED_FRAME,
    .start = beta_start,
    .stop  = beta_stop,
    .tick  = beta_tick,
    .ready = beta_ready,
};

/* 展开 DllMain、tc_products 与锚点引用；声明序就是 tick 序（§14-5），所以 alpha 在前 */
TC_PRODUCTS(&desc_alpha, &desc_beta)
