#include "facility.h"

#include "dispatch.h"
#include "hook.h"
#include "points.h"
#include "pump.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum {
    TC_FACILITY_OK = 0,
    TC_FACILITY_ERR_ARG = 1,
    TC_FACILITY_ERR_STARTED = 2,
    TC_FACILITY_ERR_TABLE = 3,
    TC_FACILITY_ERR_BUILD = 4,
    TC_FACILITY_ERR_REG = 5,
    TC_FACILITY_ERR_TRACE = 6,
} tc_facility_result;

#define TC_FACILITY_MAX_POINTS 64

typedef enum {
    TC_PHASE_IDLE = 0,
    TC_PHASE_REGISTERING = 1,
    TC_PHASE_READY = 2,
} facility_phase;

typedef struct {
    void (*handler)(tc_call*);
    void* target;
    void* next;
    forward_hook* hook;
    tc_capability cap;
    unsigned bound;
    unsigned installed;
    unsigned ready;
    unsigned enabled;
} facility_point;

static facility_point g_points[TC_FACILITY_MAX_POINTS];
static volatile LONG g_phase;

static int point_index(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return (int)i;
    }
    return -1;
}

static HMODULE module_base(uint8_t module) {
    switch (module) {
    case TC_MOD_EXE: return GetModuleHandleA(NULL);
    case TC_MOD_GAME_ENGINE: return GetModuleHandleA("game_engine.dll");
    case TC_MOD_COMPILE: return GetModuleHandleA("compile.dll");
    default: return NULL;
    }
}

/* 读不到 PE 头就报错，不回退成「跳过校验」：旧的 Steam buildid 校验正是因此永远通过 */
static int read_exe_pe_id(tc_pe_id* out) {
    HMODULE base = module_base(TC_MOD_EXE);
    if (base == NULL) return -1;
    const unsigned char* image = (const unsigned char*)base;

    uint32_t e_lfanew;
    memcpy(&e_lfanew, image + 0x3C, sizeof e_lfanew);
    const unsigned char* pe = image + e_lfanew;
    if (memcmp(pe, "PE\0\0", 4) != 0) return -1;
    const unsigned char* coff = pe + 4;
    const unsigned char* opt = coff + 20;

    uint16_t magic;
    memcpy(&magic, opt, sizeof magic);
    if (magic != 0x20bu) return -1;

    memcpy(&out->timestamp, coff + 4, sizeof out->timestamp);
    memcpy(&out->image_size, opt + 0x38, sizeof out->image_size);
    memcpy(&out->checksum, opt + 0x40, sizeof out->checksum);
    return 0;
}

static int pe_id_equal(const tc_pe_id* a, const tc_pe_id* b) {
    return a->image_size == b->image_size && a->timestamp == b->timestamp &&
           a->checksum == b->checksum;
}

/* tick 在前：返回值要透传就得靠 tc_call_next 写回 call */
static void frame_handler(tc_call* c) {
    agent_pump_tick();
    tc_call_next(c);
}

static int bind_to_dispatch(unsigned index) {
    facility_point* p = &g_points[index];
    tc_point_binding binding;
    binding.sig = k_points[index].sig;
    binding.next = p->next;
    binding.cap = p->cap;
    binding.handler = p->handler;
    tc_dispatch_set_enabled(index, (int)p->enabled);
    int rc = tc_dispatch_bind(index, &binding);
    p->ready = rc == 3 ? 1u : 0u;
    return rc;
}

/* VirtualQuery 先问一遍：memcmp 读的是目标进程内存，RVA 落点未必已映射 */
static int install_detour(unsigned index) {
    const tc_point* pt = &k_points[index];
    facility_point* p = &g_points[index];
    if (pt->prologue == NULL || pt->thunk == NULL || pt->prologue_len < 5) return 0;
    if (p->target == NULL) return 0;

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p->target, &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
        (uintptr_t)p->target + pt->prologue_len >
            (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        return 0;
    }

    void* original = NULL;
    forward_hook* hook = NULL;
    if (forward_hook_install(p->target, pt->thunk, pt->prologue, pt->prologue_len,
                             pt->prologue_len, &hook, &original) != 0) {
        return 0;
    }
    p->hook = hook;
    p->next = original;
    p->installed = 1;
    if (bind_to_dispatch(index) != 3) {
        forward_hook_disable(hook);
        p->hook = NULL;
        p->next = NULL;
        p->installed = 0;
        return 0;
    }
    return 1;
}

static int write_breadcrumb(const tc_config* cfg, tc_pe_id probed, unsigned bound,
                            unsigned installed) {
    char names[256];
    size_t used = 0;
    names[0] = '\0';
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (!g_points[i].installed) continue;
        const char* alias = k_points[i].alias != NULL ? k_points[i].alias : "?";
        int m = snprintf(names + used, sizeof names - used, "%s%s", used == 0 ? "" : ",", alias);
        if (m <= 0 || (size_t)m >= sizeof names - used) return -1;
        used += (size_t)m;
    }
    if (used == 0) {
        names[0] = '-';
        names[1] = '\0';
    }

    char line[640];
    int n = snprintf(line, sizeof line,
                     "facility_start pid=%lu tid=%lu pe=0x%lx/0x%lx/0x%lx build_id=%lu "
                     "points=%u bound=%u installed=%u names=%s\n",
                     (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(),
                     (unsigned long)probed.image_size, (unsigned long)probed.timestamp,
                     (unsigned long)probed.checksum, (unsigned long)k_points_build_id,
                     k_points_count, bound, installed, names);
    if (n <= 0 || (size_t)n >= sizeof line) return -1;

    HANDLE file = CreateFileA(cfg->log_path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return -1;
    DWORD written = 0;
    BOOL ok = WriteFile(file, line, (DWORD)n, &written, NULL);
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok || written != (DWORD)n) {
        SetLastError(err);
        return -1;
    }
    return 0;
}

static int start_failed(tc_facility_result reason) {
    InterlockedExchange(&g_phase, TC_PHASE_IDLE);
    return (int)reason;
}

int tc_attach(const char* alias, tc_capability cap, void (*fn)(tc_call*)) {
    if (g_phase == TC_PHASE_IDLE) return 0;
    if (alias == NULL || alias[0] == '\0') return 0;
    if (cap != TC_OBSERVE && cap != TC_REPLACE && cap != TC_CALL) return 0;
    if (cap != TC_CALL && fn == NULL) return 2;

    int index = point_index(alias);
    if (index < 0) return 1;
    facility_point* p = &g_points[(unsigned)index];

    if (p->installed && p->cap != cap) return 0;
    if (g_phase == TC_PHASE_READY && !p->bound) return 0;

    p->cap = cap;
    p->handler = fn;
    p->bound = 1;

    if (g_phase == TC_PHASE_READY) {
        if (p->cap == TC_CALL && p->next == NULL) p->next = p->target;
        if (p->next != NULL && bind_to_dispatch((unsigned)index) != 3) return 0;
    }
    if (g_phase == TC_PHASE_REGISTERING) return (int)TC_ATTACH_PENDING;
    return (int)TC_ATTACH_LIVE;
}

int tc_point_set_enabled(const char* alias, int enabled) {
    if (alias == NULL || alias[0] == '\0') return 0;
    if (enabled != 0 && enabled != 1) return 0;
    if (g_phase == TC_PHASE_IDLE) return 0;

    int index = point_index(alias);
    if (index < 0) return (int)TC_ATTACH_UNKNOWN;
    facility_point* p = &g_points[(unsigned)index];
    p->enabled = enabled ? 1u : 0u;
    if (p->ready && tc_dispatch_set_enabled((unsigned)index, enabled) != 0) return 0;
    return (int)TC_ATTACH_LIVE;
}

void tc_facility_disable_all(void) {
    /* 帧点排除在外：停掉它等于把 pump 也停了，而 agent.stop 是「停观察、不停服务」 */
    unsigned count = k_points_count < TC_FACILITY_MAX_POINTS ? k_points_count
                                                            : TC_FACILITY_MAX_POINTS;
    for (unsigned i = 0; i < count; ++i) {
        if (!g_points[i].installed) continue;
        if (k_points[i].kind == TC_POINT_FRAME) continue;
        g_points[i].enabled = 0;
        (void)tc_dispatch_set_enabled(i, 0);
    }
}

int tc_attached(const char* alias) {
    if (alias == NULL || alias[0] == '\0') return 0;
    int index = point_index(alias);
    if (index < 0) return 1;
    const facility_point* p = &g_points[(unsigned)index];
    if (!p->bound || !p->ready) return 2;
    return 3;
}

unsigned tc_point_count(void) { return k_points_count; }

int tc_point_status_at(unsigned index, tc_point_status* out) {
    if (out == NULL) return 1;
    if (index >= k_points_count) return 1;

    const facility_point* p = &g_points[index];
    const tc_point* pt = &k_points[index];
    out->alias = pt->alias;
    out->module = pt->module;
    out->kind = pt->kind;
    out->cap = (p->bound && pt->kind != TC_POINT_FRAME) ? (uint8_t)p->cap : (uint8_t)0;
    out->installed = p->installed ? 1u : 0u;
    out->enabled = p->enabled ? 1u : 0u;
    out->hits = tc_dispatch_hits(index);
    return 0;
}

int tc_facility_start(const tc_config* cfg, int (*reg)(void)) {
    if (cfg == NULL || cfg->log_path == NULL || cfg->log_path[0] == '\0') {
        return (int)TC_FACILITY_ERR_ARG;
    }
    if (reg == NULL) return (int)TC_FACILITY_ERR_ARG;
    if (InterlockedCompareExchange(&g_phase, TC_PHASE_REGISTERING, TC_PHASE_IDLE) != TC_PHASE_IDLE) {
        return (int)TC_FACILITY_ERR_STARTED;
    }
    memset(g_points, 0, sizeof g_points);

    if (k_points_count > TC_FACILITY_MAX_POINTS) return start_failed(TC_FACILITY_ERR_TABLE);

    tc_pe_id probed;
    if (read_exe_pe_id(&probed) != 0) return start_failed(TC_FACILITY_ERR_BUILD);
    if (!pe_id_equal(&probed, &k_points_pe_id)) return start_failed(TC_FACILITY_ERR_BUILD);

    for (unsigned i = 0; i < k_points_count; ++i) {
        HMODULE base = module_base(k_points[i].module);
        g_points[i].target = base != NULL
                                 ? (void*)((unsigned char*)base + (uintptr_t)k_points[i].rva)
                                 : NULL;
        g_points[i].enabled = 1;
    }

    /* 必须在装 detour 之前：先装会留下「拦了但没人处理」的窗口，那一刻调用被吞掉 */
    if (reg() != 0) return start_failed(TC_FACILITY_ERR_REG);

    g_phase = TC_PHASE_READY;

    (void)agent_pump_init();

    unsigned bound = 0;
    unsigned installed = 0;
    for (unsigned i = 0; i < k_points_count; ++i) {
        facility_point* p = &g_points[i];
        if (k_points[i].kind == TC_POINT_FRAME) {
            p->cap = TC_OBSERVE;
            p->handler = frame_handler;
            p->bound = 1;
        }
        if (!p->bound) continue;
        bound += 1;
        if (p->cap == TC_CALL) {
            if (p->target == NULL) continue;
            p->next = p->target;
            if (bind_to_dispatch(i) != 3) p->next = NULL;
            continue;
        }
        if (install_detour(i)) installed += 1;
    }

    if (write_breadcrumb(cfg, probed, bound, installed) != 0) {
        for (unsigned i = 0; i < k_points_count; ++i) {
            if (!g_points[i].installed) continue;
            g_points[i].enabled = 0;
            (void)tc_dispatch_set_enabled(i, 0);
        }
        return (int)TC_FACILITY_ERR_TRACE;
    }
    return (int)TC_FACILITY_OK;
}
