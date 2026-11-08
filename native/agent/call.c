#include "call.h"

#include "hooks.h"
#include "profile.h"
#include "pump.h"

#include <windows.h>

#include <stdlib.h>
#include <string.h>

typedef void (*sim_do_fn)(void*, unsigned char, long long);

/* 只按名字找画像里的 sim_do；调用契约由画像的 call_allowed 门控。 */
static sim_do_fn resolve_sim_do(void) {
    const agent_profile* profile = agent_profile_current();
    if (profile == NULL) return NULL;

    const agent_target* spec = NULL;
    for (size_t i = 0; i < profile->target_count; ++i) {
        if (strcmp(profile->targets[i].name, "sim_do") == 0) {
            spec = &profile->targets[i];
            break;
        }
    }
    if (spec == NULL || !spec->call_allowed) return NULL;

    HMODULE module = NULL;
    if (spec->module[0] != '\0' && strcmp(spec->module, AGENT_PROFILE_EXE_MODULE) != 0) {
        module = GetModuleHandleA(spec->module);
        if (module == NULL) return NULL;
    }
    return (sim_do_fn)((unsigned char*)(module ? module : GetModuleHandleA(NULL)) +
                       (uintptr_t)spec->rva);
}

typedef struct {
    sim_do_fn fn;
    unsigned char command;
    long long target;
    HANDLE done;
} sim_do_task;

static void invoke_sim_do(void* arg) {
    sim_do_task* task = (sim_do_task*)arg;
    task->fn(NULL, task->command, task->target);
    SetEvent(task->done);
}

int agent_call_sim_do(unsigned char command, long long target) {
    if (!agent_hooks_installed("pump")) return AGENT_CALL_NO_PUMP;
    if (agent_pump_stalled()) return AGENT_CALL_PUMP_STALLED;
    sim_do_fn fn = resolve_sim_do();
    if (fn == NULL) return AGENT_CALL_NO_PUMP;

    sim_do_task* task = (sim_do_task*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                sizeof *task);
    if (task == NULL) return AGENT_CALL_BUSY;
    task->fn = fn;
    task->command = command;
    task->target = target;
    task->done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (task->done == NULL) {
        HeapFree(GetProcessHeap(), 0, task);
        return AGENT_CALL_BUSY;
    }
    if (!agent_pump_post(invoke_sim_do, task)) {
        CloseHandle(task->done);
        HeapFree(GetProcessHeap(), 0, task);
        return AGENT_CALL_BUSY;
    }

    /* 任务一旦入队就由 pump 拥有；超时时不能释放 task/event（detour 仍可能用它），
       宁可泄漏这一条，也不造 use-after-free。 */
    /* 分片等待：pump 若在等待中途停摆（场景重建、帧不再来），报 pump_stalled 而不是让
       调用方吃满 10 s 再拿到泛化的 timeout（§6.3）。 */
    DWORD wait = WAIT_TIMEOUT;
    for (int waited = 0; waited < 10000; waited += AGENT_PUMP_STALL_MS) {
        wait = WaitForSingleObject(task->done, AGENT_PUMP_STALL_MS);
        if (wait == WAIT_OBJECT_0) break;
        if (agent_pump_stalled()) return AGENT_CALL_PUMP_STALLED;
    }
    if (wait != WAIT_OBJECT_0) return AGENT_CALL_TIMEOUT;
    CloseHandle(task->done);
    HeapFree(GetProcessHeap(), 0, task);
    return AGENT_CALL_OK;
}

/* 异步槽只增不复用：最多 8 个调用，避免 poll 时槽被新调用覆盖。 */
#define ASYNC_SLOTS 8
#define CALL_FREE 0
#define CALL_QUEUED 1
#define CALL_EXECUTING 2
#define CALL_DONE 3
#define CALL_FAILED 4
#define CALL_CANCELED 5

typedef struct {
    uint32_t id;
    volatile LONG state;
    int rc;
    sim_do_fn fn;
    unsigned char command;
    long long cycle;
} async_call;

static async_call g_async[ASYNC_SLOTS];
static SRWLOCK g_async_lock = SRWLOCK_INIT;

static void invoke_async(void* arg) {
    async_call* call = (async_call*)arg;
    if (InterlockedCompareExchange(&call->state, CALL_EXECUTING, CALL_QUEUED) !=
        CALL_QUEUED) {
        return; /* 已取消；不执行 */
    }
    call->fn(NULL, call->command, call->cycle);
    InterlockedExchange(&call->state, CALL_DONE);
}

int agent_call_submit(unsigned char command, long long cycle, uint32_t id) {
    if (!agent_hooks_installed("pump")) return AGENT_CALL_NO_PUMP;
    if (agent_pump_stalled()) return AGENT_CALL_PUMP_STALLED;
    sim_do_fn fn = resolve_sim_do();
    if (fn == NULL) return AGENT_CALL_NO_PUMP;

    async_call* slot = NULL;
    AcquireSRWLockExclusive(&g_async_lock);
    for (size_t i = 0; i < ASYNC_SLOTS; ++i) {
        if (g_async[i].state == CALL_FREE || g_async[i].state == CALL_DONE) {
            slot = &g_async[i];
            break;
        }
    }
    if (slot != NULL) {
        slot->id = id;
        slot->rc = AGENT_CALL_OK;
        slot->fn = fn;
        slot->command = command;
        slot->cycle = cycle;
        InterlockedExchange(&slot->state, CALL_QUEUED);
    }
    ReleaseSRWLockExclusive(&g_async_lock);
    if (slot == NULL) return AGENT_CALL_BUSY;

    if (!agent_pump_post(invoke_async, slot)) {
        InterlockedExchange(&slot->state, CALL_FREE);
        return AGENT_CALL_BUSY;
    }
    return AGENT_CALL_OK;
}

int agent_call_poll(uint32_t id, const char** phase, int* rc) {
    int found = 0;
    LONG state = CALL_FREE;
    int result = AGENT_CALL_OK;
    AcquireSRWLockShared(&g_async_lock);
    for (size_t i = 0; i < ASYNC_SLOTS; ++i) {
        if (g_async[i].state != CALL_FREE && g_async[i].id == id) {
            state = g_async[i].state;
            result = g_async[i].rc;
            found = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&g_async_lock);
    if (!found) return 0;
    if (rc != NULL) *rc = result;
    if (phase != NULL) {
        switch (state) {
        case CALL_QUEUED: *phase = "not_started"; break;
        case CALL_EXECUTING: *phase = "executing"; break;
        case CALL_DONE: *phase = "done"; break;
        case CALL_CANCELED: *phase = "canceled"; break;
        default: *phase = "failed"; break;
        }
    }
    return 1;
}

int agent_call_cancel(uint32_t id) {
    int canceled = 0;
    AcquireSRWLockExclusive(&g_async_lock);
    for (size_t i = 0; i < ASYNC_SLOTS; ++i) {
        if (g_async[i].state != CALL_FREE && g_async[i].id == id) {
            if (InterlockedCompareExchange(&g_async[i].state, CALL_CANCELED,
                                           CALL_QUEUED) == CALL_QUEUED) {
                canceled = 1;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_async_lock);
    return canceled;
}
