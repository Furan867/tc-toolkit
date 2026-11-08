/* 真实 target 的 detour：只计数 + 调 trampoline；不解析参数、不写状态。
 *
 * 具体签名来自当前构建的静态分析（docs/notes / profile 生成器），本文件只负责把调用原样
 * 转发。签名未核实的 target 不进这里；`call_allowed=false` 与这里无关 —— hook 只是观察。 */
#include "hooks.h"

#include "capture.h"
#include "hook.h"
#include "pump.h"

#include <windows.h>

#include <stdatomic.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define MAX_INSTALLED 8

typedef struct {
    char name[AGENT_PROFILE_NAME_MAX];
    forward_hook* hook;
} installed_hook;

static installed_hook g_hooks[MAX_INSTALLED];
static size_t g_hook_count;
static atomic_ullong g_counts[MAX_INSTALLED];
static volatile LONG g_enabled[MAX_INSTALLED];

/* parse_state(NimStr* src, int a, int b, out*) —— 当前构建：rcx/edx/r8d/r9。 */
typedef void (*parse_state_fn)(const void*, int, int, void*);
static parse_state_fn g_parse_state_original;
static void detour_parse_state(const void* src, int a, int b, void* out) {
    if (g_enabled[0] == 0) {
        g_parse_state_original(src, a, b, out);
        return;
    }
    atomic_fetch_add_explicit(&g_counts[0], 1, memory_order_relaxed);
    agent_capture_record(0);
    g_parse_state_original(src, a, b, out);
}

/* preorder 是 8 个机器参数（rcx/rdx/r8/r9 + 4 个栈参）；全部按 void* 原样转发。
   具体结构体由调用方解释，本层不认识。

   整条调用被在途闸门包住（§6.3）：从进来到原函数返回，pump 都不消费队列。闸门放在 disarm
   分支之外 —— 在途危险来自「preorder 还没返回」，与观察开关无关；也只有一个出口，早退多了
   也不会漏 leave（漏一次就永久停摆，见 pump.c 里的判据注释）。 */
typedef void (*preorder_fn)(void*, void*, void*, void*, void*, void*, void*, void*);
static preorder_fn g_preorder_original;
static void detour_preorder(void* a1, void* a2, void* a3, void* a4,
                            void* a5, void* a6, void* a7, void* a8) {
    agent_pump_gate_enter();
    if (g_enabled[1] != 0) {
        atomic_fetch_add_explicit(&g_counts[1], 1, memory_order_relaxed);
        agent_capture_record(1);
    }
    g_preorder_original(a1, a2, a3, a4, a5, a6, a7, a8);
    agent_pump_gate_leave();
}

/* jit(out, entry_off)：函数尾跳进产物，永不返回。 */
typedef void (*jit_fn)(void*, int);
static jit_fn g_jit_original;
static void detour_jit(void* out, int entry_off) {
    if (g_enabled[2] == 0) {
        g_jit_original(out, entry_off);
        return;
    }
    atomic_fetch_add_explicit(&g_counts[2], 1, memory_order_relaxed);
    agent_capture_record(2);
    g_jit_original(out, entry_off);
}

/* pump：game_engine.dll 的 `igInvisibleButton`（ImGui::InvisibleButton）——`igEnd` 是
   `jmp` thunk，画像已判不可 hook。这里按 ImGui 的 3 参数、bool 返回转发；只计数 + 写一条
   capture record，不排队、不调别的游戏函数。它到底是不是「每帧必调、最小化仍在调」是 G0
   实测项（§6.3），本层不自己判。 */
typedef unsigned char (*pump_fn)(const char*, const void*, int);
static pump_fn g_pump_original;
static unsigned char detour_pump(const char* id, const void* size, int flags) {
    if (g_enabled[3] == 0) {
        return g_pump_original(id, size, flags);
    }
    atomic_fetch_add_explicit(&g_counts[3], 1, memory_order_relaxed);
    agent_pump_tick();
    return g_pump_original(id, size, flags);
}

typedef struct {
    const char* name;
    void* detour;
    void** original;
    size_t count_index;
} target_hook;

static const target_hook k_targets[] = {
    {"parse_state", (void*)detour_parse_state, (void**)&g_parse_state_original, 0},
    {"preorder", (void*)detour_preorder, (void**)&g_preorder_original, 1},
    {"jit", (void*)detour_jit, (void**)&g_jit_original, 2},
    {"pump", (void*)detour_pump, (void**)&g_pump_original, 3},
};

static const target_hook* find_target(const char* name) {
    for (size_t i = 0; i < sizeof k_targets / sizeof k_targets[0]; ++i) {
        if (strcmp(k_targets[i].name, name) == 0) return &k_targets[i];
    }
    return NULL;
}

static int exe_identity_matches(const agent_profile* profile) {
    if (!profile->has_exe_identity) return 0;
    HMODULE exe = GetModuleHandleA(NULL);
    if (exe == NULL) return 0;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)exe;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((const unsigned char*)exe +
                                                           dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->OptionalHeader.SizeOfImage == profile->exe_size_of_image &&
           nt->FileHeader.TimeDateStamp == profile->exe_time_date_stamp &&
           nt->OptionalHeader.CheckSum == profile->exe_checksum;
}

/* target 的 RVA 相对它自己那个模块（§6.1）：主模块用 `GetModuleHandleA(NULL)`，
   `game_engine.dll` 这类按画像里的模块名取。取不到 = 模块没加载，那个 target 报
   unavailable，不拿别的基址凑（猜出来的基址会把 hook 装到别处）。 */
static HMODULE target_module(const char* module) {
    if (strcmp(module, AGENT_PROFILE_EXE_MODULE) == 0) return GetModuleHandleA(NULL);
    return GetModuleHandleA(module);
}

int agent_hooks_install(const agent_profile* profile) {
    if (profile == NULL || profile->target_count == 0) return 0;
    /* 模块句柄从画像里取，但「这是不是同一份构建」仍只看 EXE（§9）：画像不匹配就一个
       hook 都不装，不能因为某个 target 在别的模块里就绕过这道门。 */
    if (!exe_identity_matches(profile)) return 0;

    g_hook_count = 0;
    for (size_t i = 0; i < profile->target_count && g_hook_count < MAX_INSTALLED; ++i) {
        const agent_target* target = &profile->targets[i];
        if (!target->hookable || target->prologue_len < 5) continue;
        const target_hook* spec = find_target(target->name);
        if (spec == NULL) continue;
        /* 未指定 TC_AGENT_HOOKS 时装全部可 hook target（G0 已过，pump 默认启用）；
           指定了就只装列出的 name（G0 用 TC_AGENT_HOOKS=pump 单装一个挂点）。 */
        const char* filter = getenv("TC_AGENT_HOOKS");
        if (filter != NULL && filter[0] != 0 && strstr(filter, target->name) == NULL) {
            continue;
        }
        HMODULE module = target_module(target->module);
        if (module == NULL) continue;

        void* address = (unsigned char*)module + (uintptr_t)target->rva;
        /* RVA 是画像算出来的，落点未必已映射（模块没加载、测试目标处没这个函数）：
           直接做 memcmp 会崩。先问 VirtualQuery，提交且覆盖整段 prologue 才碰。 */
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery(address, &mbi, sizeof mbi) == 0 ||
            mbi.State != MEM_COMMIT ||
            (uintptr_t)address + target->prologue_len >
                (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
            continue;
        }
        void* original = NULL;
        forward_hook* hook = NULL;
        int rc = forward_hook_install(address, spec->detour, target->prologue,
                                      target->prologue_len, target->prologue_len,
                                      &hook, &original);
        if (rc != 0) continue;

        *spec->original = original;
        installed_hook* slot = &g_hooks[g_hook_count];
        strncpy(slot->name, target->name, sizeof slot->name - 1);
        slot->name[sizeof slot->name - 1] = '\0';
        slot->hook = hook;
        atomic_store_explicit(&g_counts[spec->count_index], 0, memory_order_relaxed);
        InterlockedExchange(&g_enabled[spec->count_index], 1);
        g_hook_count += 1;
    }
    return (int)g_hook_count;
}

size_t agent_hooks_names(const char** names, size_t max) {
    size_t n = 0;
    for (size_t i = 0; i < g_hook_count && n < max; ++i) names[n++] = g_hooks[i].name;
    return n;
}

int agent_hooks_installed(const char* name) {
    for (size_t i = 0; i < g_hook_count; ++i)
        if (strcmp(g_hooks[i].name, name) == 0) return 1;
    return 0;
}

uint64_t agent_hooks_count(const char* name) {
    const target_hook* spec = find_target(name);
    if (spec == NULL) return 0;
    return (uint64_t)atomic_load_explicit(&g_counts[spec->count_index], memory_order_relaxed);
}

void agent_hooks_disable(void) {
    for (size_t i = 0; i < MAX_INSTALLED; ++i)
        InterlockedExchange(&g_enabled[i], 0);
}

void agent_hooks_enable(void) {
    for (size_t i = 0; i < g_hook_count; ++i)
        InterlockedExchange(&g_enabled[i], 1);
}

int agent_hooks_enabled(void) {
    for (size_t i = 0; i < g_hook_count; ++i)
        if (g_enabled[i] != 0) return 1;
    return 0;
}
