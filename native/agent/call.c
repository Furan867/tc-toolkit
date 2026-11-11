#include "call.h"

#include "facility.h"
#include "points.h"
#include "pump.h"

#include <windows.h>

#include <string.h>

/* timeout_ms = 0 时的总预算。旧版把这个数写死在等待循环里，语义不变：10 s 够覆盖一次慢
   仿真调用，又不至于让 IPC 连接挂死。 */
#define CALL_DEFAULT_TIMEOUT_MS 10000u

/* 点表里这个别名的签名；没有这个别名回 NULL。
 *
 * 为什么要自己扫一遍点表：实参个数越界必须在造 tc_call 之前挡掉，而 argc 只有签名知道 ——
 * tc_call_new 不回 argc，tc_call_set_int 越界是**静默忽略**（facility.h 有意不给返回值），
 * 于是「nargs 多了一个」会悄悄变成「那个参数没写」而不是错误。这一扫与 dispatch.c /
 * facility.c 的别名解析是同一条规则，只是那两个都没导出成可共享的面。 */
static const tc_sig* alias_sig(const char* alias) {
    if (alias == NULL) return NULL;
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) {
            return k_points[i].sig;
        }
    }
    return NULL;
}

/* 泵的来源是设施自己装的帧点（facility.c 的 frame_handler 是唯一消费 pump 队列的地方）。
   所以「泵在不在」问的是那个点的 installed 位，而不是某个写死的名字：点表里哪个点标成
   TC_POINT_FRAME，就由谁喂帧，call 不该认识具体别名。 */
static int pump_installed(void) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].kind != TC_POINT_FRAME) continue;
        tc_point_status status;
        if (tc_point_status_at(i, &status) != 0) return 0;
        return status.installed != 0;
    }
    return 0;
}

/* 单飞 + 共享结果槽：一次只允许一个在途调用，结果经槽 + 事件交回。
 *
 * seq 是给「超时/停摆之后任务才姗姗来迟」准备的：那条任务已经没人等它，但它照样会执行、
 * 照样会写槽并 SetEvent（事件是它自己那次的）。槽里记 seq，读的人比一次，对不上就当没
 * 发生 —— 否则一条迟到的回报会把下一次调用的结果顶掉。 */
typedef struct {
    tc_call* call; /* 任务取走后由任务 free（成功失败都 free），调用方 post 之后不再碰 */
    HANDLE   done; /* 手动复位事件；单飞下每次调用一个，不复用 */
    uint64_t seq;
} call_job;

static volatile LONG   g_busy;
static volatile LONG64 g_seq_gen;
static SRWLOCK         g_result_lock = SRWLOCK_INIT;
static uint64_t        g_result_seq; /* 0 = 还没有任何回报 */
static int             g_result_rc;
static uint64_t        g_result_ret;

/* pump tick（主线程）里执行：整条调用通道里唯一碰游戏状态的地方。
 *
 * tc_call 在这里释放而不是由调用方释放：调用方在超时后可能早就返回了，谁先谁后不定；
 * 交给执行的人释放就只有一条路。返回值必须在 free 之前取 —— 它存在 tc_call 里，没有第二份。 */
static void run_call(void* arg) {
    call_job* job = (call_job*)arg;
    int rc = tc_call_invoke(job->call);
    uint64_t value = tc_call_ret(job->call);
    tc_call_free(job->call);

    AcquireSRWLockExclusive(&g_result_lock);
    g_result_seq = job->seq;
    g_result_rc = rc;
    g_result_ret = value;
    ReleaseSRWLockExclusive(&g_result_lock);

    SetEvent(job->done);
}

/* 把 tc_call_invoke 的返回码翻成调用方的口径：0 = 调过了，2 = 这个点没有原入口
   （没绑上 / 模块没加载 / 序言不符没装成）。1 只在 call 为 NULL 时出现，句柄是我们自己
   造的，按 BAD_ALIAS 报免得静默算成功；-1 是「槽里的回报不是这一次的」（seq 对不上），
   对调用方的含义就是结果没拿到。 */
static agent_call_err map_invoke_rc(int rc) {
    if (rc == 0) return AGENT_CALL_OK;
    if (rc == 2) return AGENT_CALL_NOT_CALLABLE;
    if (rc == 1) return AGENT_CALL_BAD_ALIAS;
    return AGENT_CALL_TIMEOUT;
}

agent_call_err agent_call_submit(const char* alias, const uint64_t* args, unsigned nargs,
                                 unsigned timeout_ms, uint64_t* ret) {
    if (ret != NULL) *ret = 0; /* 只有拿到 OK 才会被覆盖 */
    if (args == NULL && nargs != 0) return AGENT_CALL_BAD_ALIAS;

    const tc_sig* sig = alias_sig(alias);
    if (sig == NULL || nargs > (unsigned)sig->argc) return AGENT_CALL_BAD_ALIAS;

    /* 顺序：能不能调（点表）→ 有没有人执行（帧点）→ 在不在停摆 → 有没有在途。反过来的话，
       一个没装泵的进程会先拿到 BUSY，而真正的原因是没有泵。 */
    if (!pump_installed()) return AGENT_CALL_PUMP_MISSING;
    if (agent_pump_stalled()) return AGENT_CALL_PUMP_STALLED;
    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) return AGENT_CALL_BUSY;

    agent_call_err err = AGENT_CALL_OK;
    tc_call* call = tc_call_new(alias); /* 别名非法时 NULL —— 与上面的 sig 查表同一条判据 */
    if (call == NULL) {
        err = AGENT_CALL_BAD_ALIAS;
        goto out;
    }
    for (unsigned i = 0; i < nargs; ++i) tc_call_set_int(call, (int)i, (long long)args[i]);

    call_job* job = (call_job*)HeapAlloc(GetProcessHeap(), 0, sizeof *job);
    if (job == NULL) {
        /* 没有「资源不够」这个码，也没有一个能表达 OOM 的既有口径：按「这次发不出去」报 BUSY。 */
        tc_call_free(call);
        err = AGENT_CALL_BUSY;
        goto out;
    }
    job->call = call;
    job->seq = (uint64_t)InterlockedIncrement64(&g_seq_gen);
    job->done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (job->done == NULL) {
        tc_call_free(call);
        HeapFree(GetProcessHeap(), 0, job);
        err = AGENT_CALL_BUSY;
        goto out;
    }

    if (!agent_pump_post(run_call, job)) {
        /* 没进队列 = 任务不存在，job 与 call 还都在自己手里，可以全放掉。 */
        tc_call_free(call);
        CloseHandle(job->done);
        HeapFree(GetProcessHeap(), 0, job);
        err = AGENT_CALL_BUSY;
        goto out;
    }

    /* 从这里起 tc_call 归任务所有（见 run_call）。job 在等到事件后由这里释放；等不到就
       不释放 —— 任务可能还在队列里、之后某一帧会写 job->call 与 job->done，现在释放就是
       use-after-free。宁可漏掉这一条 job + 事件，也不砸已经投出去的任务。 */
    /* 分片等待：每片的长度就是停摆判据自己的时间窗（AGENT_PUMP_STALL_MS，与 pump.c 同一个
       数）。这样帧停摆时立刻回 pump_stalled，而不是让调用方吃满整个 timeout 才拿到一个
       泛化的 timeout —— 那两件事对调用方的含义完全不同。 */
    unsigned budget = timeout_ms != 0 ? timeout_ms : CALL_DEFAULT_TIMEOUT_MS;
    unsigned waited = 0;
    int got = 0;
    for (;;) {
        unsigned slice = budget - waited;
        if (slice == 0) break;
        if (slice > (unsigned)AGENT_PUMP_STALL_MS) slice = (unsigned)AGENT_PUMP_STALL_MS;
        if (WaitForSingleObject(job->done, (DWORD)slice) == WAIT_OBJECT_0) {
            got = 1;
            break;
        }
        waited += slice;
        if (agent_pump_stalled()) {
            err = AGENT_CALL_PUMP_STALLED;
            goto out;
        }
    }
    if (!got) {
        err = AGENT_CALL_TIMEOUT;
        goto out;
    }

    int rc = -1;
    uint64_t value = 0;
    AcquireSRWLockShared(&g_result_lock);
    if (g_result_seq == job->seq) {
        rc = g_result_rc;
        value = g_result_ret;
    }
    ReleaseSRWLockShared(&g_result_lock);
    err = map_invoke_rc(rc);
    if (err == AGENT_CALL_OK && ret != NULL) *ret = value;

    /* 事件已经置位 = 任务在写结果之前就做完了全部对 job 的访问，这里释放安全。 */
    CloseHandle(job->done);
    HeapFree(GetProcessHeap(), 0, job);

out:
    InterlockedExchange(&g_busy, 0);
    return err;
}
