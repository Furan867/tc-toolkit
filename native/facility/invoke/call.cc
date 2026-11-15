#include "invoke/call.hh"

#include "core/core_point.hh"   /* tc_core_point_state：帧点 LIVE 与否只有它知道 */
#include "core/core_product.hh" /* tc_core_product_active：出队时判产品还活着吗 */
#include "core/core_runtime.hh" /* 主线程 id：同步执行还是投队列由它决定 */
#include "attach/dispatch.hh"     /* TC_OWNER_FACILITY / tc_dispatch_invoke */
#include "facility.h"     /* TC_ERR_*：本文件的返回值就是这一档 */
#include "attach/points.h"       /* 别名 → 点索引：签名只有点表知道 */
#include "invoke/pump.hh"         /* 队列、停摆判据 */

#include <windows.h>

#include <string.h>

#define CALL_DEFAULT_TIMEOUT_MS 10000u

/* 单飞：全进程一条槽，不排队。第二次进来立刻回 BUSY —— 排队的第二次是「等到什么时候」没有答案，
   而排队期间游戏状态已经开始变了，返回值再读出来就是另一个时刻的答案。 */
static volatile LONG g_busy;

static int alias_point_index(const char* alias) {
    if (alias == NULL || alias[0] == '\0') return -1;
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return (int)i;
    }
    return -1;
}

/* 帧点没 LIVE 就是「pump 没装」：投进去的任务没人取，等到超时再说只是把立刻能报的错拖成 10 秒。
   判据是「**任一**帧点 LIVE」而不是第一个：帧点不止一个（`frame.pump` 每帧都到、`frame.tick`
   只在编辑器里），单个点上「装上了」不等于「泵会转」，但反之反过来说不通 —— 只要有一个每帧真
   到，任务就会被取走。取「全没装」才算没装，与启用位无关：装上的点就算 handler 被停用，
   pump 也是设施自己在下游拨的。 */
static int frame_live(unsigned index) {
    return tc_core_point_state(index) == TC_STATE_LIVE;
}

int tc_call_frame_ready(int (*is_live)(unsigned index)) {
    if (is_live == NULL) return 0;
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].kind != TC_POINT_FRAME) continue;
        if (is_live(i)) return 1;
    }
    return 0; /* 一个 LIVE 的帧点都没有（包含「一个帧点都没装」）：没人拨泵 */
}

static int pump_ready(void) {
    return tc_call_frame_ready(frame_live);
}

/* 等待方与队列各持一份引用，谁最后走谁释放：等到结果的那次由等待方释放，超时之后那次由任务释放。
   没有这一份计数，超时方要么泄漏（不敢释放）、要么释放了还在队列里的 job（UAF）。 */
typedef struct {
    volatile LONG refs;
    HANDLE        done;
    int           owner; /* 发起方：出队时靠它判 active（TC_OWNER_FACILITY = 设施自己） */
    unsigned      point;
    unsigned      nargs;
    int           rc;
    uint64_t      value;
    uint64_t      args[TC_MAX_ARGS];
} call_job;

static void job_release(call_job* job) {
    if (InterlockedDecrement(&job->refs) != 0) return;
    CloseHandle(job->done);
    HeapFree(GetProcessHeap(), 0, job);
}

static call_job* job_new(int owner, unsigned point, const uint64_t* args, unsigned nargs) {
    call_job* job = (call_job*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *job);
    if (job == NULL) return NULL;
    job->done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (job->done == NULL) {
        HeapFree(GetProcessHeap(), 0, job);
        return NULL;
    }
    job->refs = 2;
    job->owner = owner;
    job->point = point;
    job->nargs = nargs;
    for (unsigned i = 0; i < nargs; ++i) job->args[i] = args[i];
    return job;
}

/* 出队时再判一次 active：入队那刻产品还活着，等轮到它跑时可能已经被 disable 了 —— 那还是为一个
   已停的产品碰关卡/仿真状态。投递方还在等结果，所以不能安静丢掉：写 NOT_CALLABLE 让它知道没执行。
   设施自己发起的（TC_OWNER_FACILITY）不判：没有产品能 disable 它。 */
static int owner_active(int owner) {
    if (owner == TC_OWNER_FACILITY) return 1;
    if (owner < 0) return 0;
    return tc_core_product_active((unsigned)owner);
}

/* 跑在 pump（游戏主线程）。写 rc/value 在 SetEvent 之前，等的人看到信号就看得到结果 */
static void run_job(void* arg) {
    call_job* job = (call_job*)arg;
    job->value = 0;
    if (owner_active(job->owner)) {
        job->rc = tc_dispatch_invoke(job->point, job->args, job->nargs, &job->value);
    } else {
        job->rc = TC_ERR_NOT_CALLABLE;
    }
    SetEvent(job->done);
    job_release(job);
}

int tc_call_submit(int owner, const char* alias, const uint64_t* args, unsigned nargs,
                   unsigned timeout_ms, uint64_t* ret) {
    /* 单飞槽是全进程一条（§15.7），owner 不参与互斥：它只决定这次调用算谁的在途，
       以及出队时该问哪个产品还 active（见 run_job）。 */
    if (ret != NULL) *ret = 0;

    /* NULL 与「查不到」要分开：前者是调用方写错，后者是点表里真没这个名字。
       合在一起会让「传了个 NULL」在日志里读成「这个点不存在」，排查方向直接跑偏。 */
    if (alias == NULL) return TC_ERR_ARG;
    int index = alias_point_index(alias);
    if (index < 0) return TC_ERR_UNKNOWN_ALIAS;
    const tc_sig* sig = k_points[index].sig;
    if (sig == NULL) return TC_ERR_NOT_CALLABLE; /* 生成器漏了签名：这个点没有可复现的调用形状 */
    /* argc 只有签名知道：nargs 多一格就是「照签名调用」这件事做不到，少一格按 0 传 */
    if (nargs > (unsigned)sig->argc) return TC_ERR_ARG;
    if (nargs != 0 && args == NULL) return TC_ERR_ARG;

    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) return TC_ERR_BUSY;

    int err = TC_ERR_NONE;
    const unsigned long self_tid = (unsigned long)GetCurrentThreadId();
    const unsigned long main_tid = agent_pump_main_tid();
    /* 这几个声明提到第一个 `goto out` 之前：C++ 禁止跳过带初始化的声明（C17 允许，所以这段在 C 里
       编得过）。`out` 只做「放下单飞槽并返回」，不读它们，所以初值取 0 不影响任何判据。 */
    call_job* job = NULL;
    unsigned  budget = 0;
    unsigned  waited = 0;

    if (main_tid != 0 && main_tid == self_tid) {
        /* 已经在主线程上：绕队列就得多等一帧，而这一帧期间游戏状态还在变 */
        uint64_t value = 0;
        err = tc_dispatch_invoke((unsigned)index, args, nargs, &value);
        if (err == TC_ERR_NONE && ret != NULL) *ret = value;
        goto out;
    }
    if (main_tid == 0) {
        /* 认不出调用者是谁：投进队列万一调用者就是主线程，就是自己等自己。这段窗口只在启动第 1 步
           之前，那时除主线程外没有线程会调到这里，所以一律拒绝不损失什么 */
        err = TC_ERR_PHASE;
        goto out;
    }
    if (!pump_ready()) {
        err = TC_ERR_PHASE;
        goto out;
    }
    if (agent_pump_stalled()) {
        /* 帧停着就别投了：投进去的任务会在帧恢复后跑，可发起方早就收到超时了 */
        err = TC_ERR_TIMEOUT;
        goto out;
    }

    job = job_new(owner, (unsigned)index, args, nargs);
    if (job == NULL) {
        err = TC_ERR_QUEUE_FULL; /* 没有「内存不足」这一档：收不下这次调用，与队列满同等对待 */
        goto out;
    }
    if (agent_pump_post(run_job, job) != 0) {
        /* 任务没入队 = 没有第二份引用，直接放掉两份 */
        job_release(job);
        job_release(job);
        err = TC_ERR_QUEUE_FULL;
        goto out;
    }

    /* 从这里起 job 归队列。等到了就是这次调用的结果；等不到就放掉自己那份引用，
       迟到的任务照样跑得完、跑完自己释放 —— 那条任务之后仍会执行，所以非 NONE 之后别假定游戏状态 */
    budget = timeout_ms != 0 ? timeout_ms : CALL_DEFAULT_TIMEOUT_MS;
    err = TC_ERR_TIMEOUT;
    while (waited < budget) {
        unsigned slice = budget - waited;
        /* 分片长度取停摆判据自己的时间窗：帧停了要立刻回超时，而不是吃满整个预算 */
        if (slice > (unsigned)AGENT_PUMP_STALL_MS) slice = (unsigned)AGENT_PUMP_STALL_MS;
        if (WaitForSingleObject(job->done, (DWORD)slice) == WAIT_OBJECT_0) {
            err = job->rc;
            if (err == TC_ERR_NONE && ret != NULL) *ret = job->value;
            break;
        }
        waited += slice;
        if (agent_pump_stalled()) break;
    }
    job_release(job);

out:
    InterlockedExchange(&g_busy, 0);
    return err;
}
