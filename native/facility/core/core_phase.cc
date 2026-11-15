#include "core/core_phase.hh"

#include <windows.h>

#include <stdio.h>

/* 相位是启动期单写、其余时刻多读的量：用 LONG + Interlocked 而不是裸 int，
   因为控制面在 IPC 线程上随时会读它。 */
static volatile LONG g_phase = TC_PHASE_IDLE;

static char      g_cfg_path[MAX_PATH];
static tc_config g_cfg;
static int       g_cfg_valid;
static int       g_ipc_up;

tc_core_phase tc_core_phase_get(void) { return (tc_core_phase)g_phase; }

int tc_core_is_ready(void) { return g_phase == TC_PHASE_READY; }

void tc_core_phase_set(tc_core_phase phase) { InterlockedExchange(&g_phase, (LONG)phase); }

int tc_core_phase_try_claim_start(void) {
    return InterlockedCompareExchange(&g_phase, TC_PHASE_CLAIMING, TC_PHASE_IDLE) == TC_PHASE_IDLE
               ? 1
               : 0;
}

void tc_core_phase_abort_start(void) { InterlockedExchange(&g_phase, TC_PHASE_IDLE); }

int tc_core_config_set(const char* cfg_path, unsigned flags) {
    if (cfg_path == NULL) return -1;
    /* 放不下就不记：截断的路径会让日志和记录写到一个说不清的目录里，比报错更难查 */
    int n = snprintf(g_cfg_path, sizeof g_cfg_path, "%s", cfg_path);
    if (n <= 0 || (size_t)n >= sizeof g_cfg_path) return -1;
    g_cfg.cfg_path = g_cfg_path;
    g_cfg.flags = flags;
    g_cfg_valid = 1;
    return 0;
}

const tc_config* tc_core_config(void) { return g_cfg_valid ? &g_cfg : NULL; }

const char* tc_core_config_path(void) { return g_cfg_valid ? g_cfg_path : NULL; }

int tc_core_ipc_up(void) { return g_ipc_up; }

void tc_core_set_ipc_up(int up) { g_ipc_up = up != 0 ? 1 : 0; }
