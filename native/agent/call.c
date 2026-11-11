#include "call.h"

#include "facility.h"
#include "points.h"
#include "pump.h"

#include <windows.h>

#include <string.h>

#define CALL_DEFAULT_TIMEOUT_MS 10000u

/* argc 只有签名知道，而 tc_call_set_int 越界是静默忽略：nargs 多一个会变成「那个参数没写」 */
static const tc_sig* alias_sig(const char* alias) {
    if (alias == NULL) return NULL;
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) {
            return k_points[i].sig;
        }
    }
    return NULL;
}

static int pump_installed(void) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].kind != TC_POINT_FRAME) continue;
        tc_point_status status;
        if (tc_point_status_at(i, &status) != 0) return 0;
        return status.installed != 0;
    }
    return 0;
}

/* seq 给迟到的任务用：它照样写槽并 SetEvent，读的人比对 seq，对不上就当没发生 */
typedef struct {
    tc_call* call;
    HANDLE   done;
    uint64_t seq;
} call_job;

static volatile LONG   g_busy;
static volatile LONG64 g_seq_gen;
static SRWLOCK         g_result_lock = SRWLOCK_INIT;
static uint64_t        g_result_seq;
static int             g_result_rc;
static uint64_t        g_result_ret;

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

static agent_call_err map_invoke_rc(int rc) {
    if (rc == 0) return AGENT_CALL_OK;
    if (rc == 2) return AGENT_CALL_NOT_CALLABLE;
    if (rc == 1) return AGENT_CALL_BAD_ALIAS;
    return AGENT_CALL_TIMEOUT;
}

agent_call_err agent_call_submit(const char* alias, const uint64_t* args, unsigned nargs,
                                 unsigned timeout_ms, uint64_t* ret) {
    if (ret != NULL) *ret = 0;
    if (args == NULL && nargs != 0) return AGENT_CALL_BAD_ALIAS;

    const tc_sig* sig = alias_sig(alias);
    if (sig == NULL || nargs > (unsigned)sig->argc) return AGENT_CALL_BAD_ALIAS;

    if (!pump_installed()) return AGENT_CALL_PUMP_MISSING;
    if (agent_pump_stalled()) return AGENT_CALL_PUMP_STALLED;
    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) return AGENT_CALL_BUSY;

    agent_call_err err = AGENT_CALL_OK;
    tc_call* call = tc_call_new(alias);
    if (call == NULL) {
        err = AGENT_CALL_BAD_ALIAS;
        goto out;
    }
    for (unsigned i = 0; i < nargs; ++i) tc_call_set_int(call, (int)i, (long long)args[i]);

    call_job* job = (call_job*)HeapAlloc(GetProcessHeap(), 0, sizeof *job);
    if (job == NULL) {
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
        tc_call_free(call);
        CloseHandle(job->done);
        HeapFree(GetProcessHeap(), 0, job);
        err = AGENT_CALL_BUSY;
        goto out;
    }

    /* 从这里起 tc_call 归任务所有，等不到事件就不释放 job：任务还可能在队列里，强释放是 UAF */
    /* 分片长度取停摆判据自己的时间窗（AGENT_PUMP_STALL_MS）：帧停摆时立刻回 pump_stalled，而不是吃满 timeout */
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

    CloseHandle(job->done);
    HeapFree(GetProcessHeap(), 0, job);

out:
    InterlockedExchange(&g_busy, 0);
    return err;
}
