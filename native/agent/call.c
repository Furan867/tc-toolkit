#include "call.h"

#include "hooks.h"
#include "profile.h"
#include "pump.h"

#include <windows.h>

#include <stdlib.h>
#include <string.h>

typedef void (*sim_do_fn)(void*, unsigned char, long long);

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
    const agent_profile* profile = agent_profile_current();
    if (profile == NULL) return AGENT_CALL_NO_PUMP;

    const agent_target* spec = NULL;
    for (size_t i = 0; i < profile->target_count; ++i) {
        if (strcmp(profile->targets[i].name, "sim_do") == 0) {
            spec = &profile->targets[i];
            break;
        }
    }
    if (spec == NULL || !spec->call_allowed) return AGENT_CALL_NO_PUMP;
    if (!agent_hooks_installed("pump")) return AGENT_CALL_NO_PUMP;

    HMODULE module = NULL;
    if (spec->module[0] != '\0' && strcmp(spec->module, AGENT_PROFILE_EXE_MODULE) != 0) {
        module = GetModuleHandleA(spec->module);
        if (module == NULL) return AGENT_CALL_NO_PUMP;
    }
    sim_do_fn fn = (sim_do_fn)((unsigned char*)(module ? module : GetModuleHandleA(NULL)) +
                               (uintptr_t)spec->rva);

    sim_do_task* task = (sim_do_task*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                sizeof *task);
    if (task == NULL) return AGENT_CALL_NO_PUMP;
    task->fn = fn;
    task->command = command;
    task->target = target;
    task->done = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (task->done == NULL) {
        HeapFree(GetProcessHeap(), 0, task);
        return AGENT_CALL_NO_PUMP;
    }
    if (!agent_pump_post(invoke_sim_do, task)) {
        CloseHandle(task->done);
        HeapFree(GetProcessHeap(), 0, task);
        return AGENT_CALL_NO_PUMP;
    }

    /* 任务一旦入队就由 pump 拥有；超时时不能释放 task/event（detour 仍可能用它），
       宁可泄漏这一条，也不造 use-after-free。 */
    DWORD wait = WaitForSingleObject(task->done, 10000);
    if (wait != WAIT_OBJECT_0) return AGENT_CALL_TIMEOUT;
    CloseHandle(task->done);
    HeapFree(GetProcessHeap(), 0, task);
    return AGENT_CALL_OK;
}
