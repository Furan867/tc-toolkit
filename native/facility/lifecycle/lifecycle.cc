/* 设施的 14 步启动、claim 分配与产品生命周期（`stop` 延迟、tick、开关）。
 *
 * 产品表与点绑定表的**状态**不在这个文件里，在 `core/`（`core_product.cc` / `core_point.cc`）：
 * 调用层（`call.cc`）与控制面（`ipc.cc`）也要读它们，留在这里就会形成 生命周期 ↔ 调用层 的环。
 * 本文件只做「谁该在哪一步改哪个字段」这件事。
 *
 * 热路径不在这里：thunk → tc_dispatch 全程只读 dispatch.cc 的冻结表。
 */
#include "facility.h"

#include "agent.h"
#include "capture/capture.hh"
#include "core/core_phase.hh"
#include "core/core_point.hh"
#include "core/core_product.hh"
#include "core/core_runtime.hh"
#include "attach/dispatch.hh"
#include "facility_host.h" /* tc_config / TC_START_* / tc_facility_main：启动入口归宿主 */
/* 机制头（`hook.h` / `ring.h` / `forward.h`）保持 C：本步不转它们。C++ TU 里它们的声明必须落在
   `extern "C"` 里，否则链接期按修饰名找 `forward_*` —— 那是 undefined reference，不是类型错。 */
extern "C" {
#include "hook.h"
}
#include "control/ipc.hh"
#include "lifecycle/lifecycle_internal.hh"
#include "attach/points.h"
#include "invoke/pump.hh"
#include "worker/worker.hh"

#include <windows.h>

#include <assert.h> /* static_assert：TC_OWNER_FACILITY 与 capture 的 int16 owner 有耦合 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 同帧守卫：帧点有两个（`frame.pump` 主菜单与编辑器都到、`frame.tick` 只在编辑器里），一次主循环
   可能两个都命中。没有它，同一帧会走两遍 check_pending_stops / pump / 产品 tick —— tick 翻倍，
   而 `stop` 的「至少晚一帧」被第二次调用当场吃掉，变成同一帧里调 drop。
   判据是毫秒时间戳相等：同一帧的两个帧点必然落在同一毫秒（两次调用之间只隔几条指令），而游戏
   的帧永远慢于 1 ms，所以「每毫秒最多推进一次」不丢任何一帧。不按点号排序判先后：那要求两个点
   的到达次序固定，而它取决于游戏代码，不取决于我们装了什么。 */
static uint64_t g_last_frame_ms;
static int      g_frame_seen;

static_assert(TC_OWNER_FACILITY == -1, "capture 用 int16 存 owner，-1 是设施自己");

/* ---------------------------------------------------------------- 点表与模块 */

static int point_index(const char* alias) {
    if (alias == NULL) return -1;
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

/* -------------------------------------------------------------- 主线程 id */

typedef struct {
    DWORD pid;
    DWORD tid;
} find_main_ctx;

static BOOL CALLBACK find_main_cb(HWND wnd, LPARAM param) {
    find_main_ctx* ctx = (find_main_ctx*)(void*)param;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(wnd, &pid);
    if (pid != ctx->pid || tid == 0) return TRUE;
    if (!IsWindowVisible(wnd)) return TRUE;
    /* 没标题的窗口多半是隐藏的工具窗口，它们的线程不一定跑帧循环 */
    if (GetWindowTextLengthA(wnd) == 0) return TRUE;
    ctx->tid = tid;
    return FALSE;
}

/* 取不到就回 0：调用层据此拒绝「主线程自己调 tc_call_submit」，而不是假定调用者就是主线程
   ——假定错了的表现是自己等自己，直到超时。 */
static unsigned long find_main_thread(void) {
    find_main_ctx ctx;
    ctx.pid = GetCurrentProcessId();
    ctx.tid = 0;
    EnumWindows(find_main_cb, (LPARAM)(void*)&ctx);
    return (unsigned long)ctx.tid;
}

/* --------------------------------------------------------------- 产品表 */

static int load_products(void) {
    HMODULE self = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(const void*)&load_products, &self)) {
        return -1;
    }
    typedef const tc_product_desc* const* (*products_fn)(unsigned*);
    products_fn fn = (products_fn)(void*)GetProcAddress(self, "tc_products");
    if (fn == NULL) return -1;

    unsigned n = 0;
    const tc_product_desc* const* arr = fn(&n);
    if (n > TC_MAX_PRODUCTS) return -1;
    if (n > 0 && arr == NULL) return -1;
    for (unsigned i = 0; i < n; ++i) {
        if (arr[i] == NULL) return -1;
        if (tc_core_product_add(arr[i]) < 0) return -1;
    }
    return 0;
}

/* needs 里只认这三个位；其余能力恒可用，不算需求 */
static int needs_satisfied(unsigned needs) {
    if ((needs & TC_NEED_CAPTURE) != 0 && agent_capture_path() == NULL) return 0;
    if ((needs & TC_NEED_IPC) != 0 && !tc_core_ipc_up()) return 0;
    /* TC_NEED_FRAME 不参与判据（恒真）：帧点是设施在第 7 步自绑的，与本产品有没有 claim 到点
       无关。判在这里等于「帧点还没装上就把产品禁用」，而那时它本来也还没到能跑的时机。 */
    return 1;
}

/* ---------------------------------------------------------------- claim */

static int product_of(const tc_product* me) { return tc_core_product_index(me); }

int tc_claim_point(tc_product* me, const char* alias, tc_capability cap, void (*fn)(tc_call*)) {
    int owner = product_of(me);
    if (owner < 0 || alias == NULL || alias[0] == '\0') return TC_ERR_ARG;
    if (cap != TC_OBSERVE && cap != TC_REPLACE && cap != TC_CALL) return TC_ERR_ARG;
    if (cap != TC_CALL && fn == NULL) return TC_ERR_ARG;
    if (tc_core_phase_get() != TC_PHASE_CLAIMING) return TC_ERR_PHASE;

    int index = point_index(alias);
    if (index < 0) return TC_ERR_UNKNOWN_ALIAS;
    /* 帧点是设施自己的：按 kind 拒绝，不看有没有人抢过 —— 抢没抢过是运行期的另一件事 */
    if (k_points[index].kind != TC_POINT_USER) return TC_ERR_ARG;

    tc_core_point* p = tc_core_point_at((unsigned)index);
    if (p == NULL) return TC_ERR_ARG;
    if (p->claimed) return TC_ERR_TAKEN;

    p->owner = owner;
    p->cap = cap;
    p->handler = fn;
    p->claimed = 1;
    tc_core_product_set_points_owned((unsigned)owner,
                                     tc_core_product_points_owned((unsigned)owner) + 1);
    return TC_ERR_NONE;
}

int tc_claim_verb(tc_product* me, const char* verb, size_t reply_cap,
                  int (*fn)(const char* req, char* reply, size_t cap)) {
    int owner = product_of(me);
    if (owner < 0 || verb == NULL || verb[0] == '\0' || fn == NULL) return TC_ERR_ARG;
    if (reply_cap == 0) return TC_ERR_ARG;
    if (tc_core_phase_get() != TC_PHASE_CLAIMING) return TC_ERR_PHASE;
    /* 表满与重名都是 TC_ERR_TAKEN：产品能做的处置一样（换个名字或认了），值不回两档 */
    if (tc_core_verb_add(owner, verb, reply_cap, fn) != 0) return TC_ERR_TAKEN;
    return TC_ERR_NONE;
}

/* start 失败：把这次 claims 全撤掉，否则别的产品再也拿不到这些点 */
static void revoke_product(int owner) {
    tc_core_point_release_owner(owner);
    tc_core_verb_drop_owner(owner);
    tc_core_product_set_points_owned((unsigned)owner, 0u);
}

/* ------------------------------------------------------------ detour 装配 */

/* stop 要等一帧再调：disable 那一刻还在跑 handler，立刻调 stop 就是在产品自己身上拆台。
   两档推进（1 → 2 → 调）保证「至少晚一帧」，而 busy 归零保证「在途真的没了」。 */
static void check_pending_stops(void) {
    unsigned count = tc_core_product_count();
    for (unsigned i = 0; i < count; ++i) {
        int pending = tc_core_product_stop_pending(i);
        if (pending == 1) {
            tc_core_product_set_stop_pending(i, 2);
            continue;
        }
        if (pending != 2) continue;
        if (tc_product_busy(i) != 0) continue;
        tc_core_product_set_stop_pending(i, 0);
        const tc_product_desc* desc = tc_core_product_desc(i);
        if (desc != NULL && desc->stop != NULL) desc->stop(tc_core_product_at(i));
    }
}

/* now_ms 由调用方传：同一帧里各产品看到的时间必须一致，否则窗口配对（两次 tick 相减）会把
   取时钟的那点抖动记成产品自己的耗时。顺序按产品表声明序，也是给窗口配对用的。 */
static void run_product_ticks(uint64_t now_ms) {
    unsigned count = tc_core_product_count();
    for (unsigned i = 0; i < count; ++i) {
        const tc_product_desc* desc = tc_core_product_desc(i);
        if (desc == NULL) continue;
        if (!tc_core_product_active(i)) continue;
        if ((desc->needs & TC_NEED_FRAME) == 0) continue;
        if (desc->tick == NULL) continue;
        desc->tick(tc_core_product_at(i), now_ms);
    }
}

/* tick 在前：返回值要透传就得靠 tc_call_next 写回 call。
   原实现（tc_call_next）**每次**都调：守卫管的是设施的推进，不是游戏的行为 —— 吞掉原实现
   游戏就不清纹理 / 不建 UI 了。 */
static void frame_handler(tc_call* c) {
    (void)tc_facility_frame_advance(GetTickCount64());
    tc_call_next(c);
}

int tc_facility_frame_advance(uint64_t now_ms) {
    if (g_frame_seen && now_ms == g_last_frame_ms) return 0;
    g_frame_seen = 1;
    g_last_frame_ms = now_ms;
    /* `--exe` 路径注入时主窗口还没建，第 1 步的 find_main_thread() 拿到 0，而帧 handler 本来
       就在主线程上跑 —— 不在这里补，tc_call_submit 从别的线程会永远回 TC_ERR_PHASE。 */
    if (agent_pump_main_tid() == 0) agent_pump_set_main_tid((unsigned long)GetCurrentThreadId());
    check_pending_stops();
    agent_pump_tick();
    run_product_ticks(now_ms);
    return 1;
}

static int bind_point(unsigned index) {
    const tc_core_point* p = tc_core_point_at(index);
    if (p == NULL) return 0;
    tc_point_binding binding;
    binding.sig = k_points[index].sig;
    binding.next = p->next;
    binding.cap = p->cap;
    binding.handler = p->handler;
    binding.owner = p->owner;
    if (tc_dispatch_bind(index, &binding) != 0) return 0;
    (void)tc_dispatch_set_enabled(index, 1);
    return 1;
}

/* VirtualQuery 先问一遍：memcmp 读的是目标进程内存，RVA 落点未必已映射 */
static int install_detour(unsigned index) {
    const tc_point* pt = &k_points[index];
    tc_core_point* p = tc_core_point_at(index);
    if (p == NULL) return 0;
    /* 装不上的原因必须落盘：§13 说单点失败只影响自己，可没有原因就分不清是「游戏换了」
       还是「这段内存不可写」，下次只能重来一遍。 */
    if (pt->prologue == NULL || pt->thunk == NULL || pt->prologue_len < 5) {
        tc_log(NULL, "install skip point=%u reason=no_gen prologue=%p thunk=%p len=%u\n",
               index, (const void*)pt->prologue, (const void*)pt->thunk, pt->prologue_len);
        return 0;
    }
    if (p->target == NULL) {
        tc_log(NULL, "install skip point=%u reason=no_target alias=%s\n", index,
               pt->alias != NULL ? pt->alias : "?");
        return 0;
    }

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p->target, &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
        (uintptr_t)p->target + pt->prologue_len >
            (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        tc_log(NULL, "install fail point=%u reason=vmem target=%p state=%lu\n", index,
               p->target, (unsigned long)mbi.State);
        return 0;
    }

    void* original = NULL;
    forward_hook* hook = NULL;
    if (forward_hook_install(p->target, pt->thunk, pt->prologue, pt->prologue_len,
                             pt->prologue_len, &hook, &original) != 0) {
        tc_log(NULL, "install fail point=%u reason=forward_install target=%p len=%u\n", index,
               p->target, pt->prologue_len);
        return 0;
    }
    p->hook = hook;
    p->next = original;
    p->installed = 1;
    if (!bind_point(index)) {
        tc_log(NULL, "install fail point=%u reason=bind target=%p\n", index, p->target);
        forward_hook_disable(hook);
        p->hook = NULL;
        p->next = NULL;
        p->installed = 0;
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ 日志 */

static void append_line(const char* file_name, const char* line, size_t len) {
    const char* cfg_path = tc_core_config_path();
    if (cfg_path == NULL) return;
    char path[MAX_PATH];
    const char* slash = strrchr(cfg_path, '\\');
    const char* slash2 = strrchr(cfg_path, '/');
    if (slash2 != NULL && (slash == NULL || slash2 > slash)) slash = slash2;
    int n = 0;
    if (slash != NULL) {
        n = snprintf(path, sizeof path, "%.*s\\%s", (int)(slash - cfg_path), cfg_path, file_name);
    } else {
        n = snprintf(path, sizeof path, "%s", file_name);
    }
    if (n <= 0 || (size_t)n >= sizeof path) return;

    HANDLE file = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    (void)WriteFile(file, line, (DWORD)len, &written, NULL);
    CloseHandle(file);
}

void tc_log(tc_product* me, const char* fmt, ...) {
    (void)me;
    if (fmt == NULL) return;
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof line) n = (int)sizeof line - 1;
    append_line("facility.log", line, (size_t)n);
}

static void breadcrumb(const tc_pe_id* probed, unsigned bound, unsigned installed) {
    char names[512];
    size_t used = 0;
    names[0] = '\0';
    for (unsigned i = 0; i < k_points_count && i < TC_MAX_POINTS; ++i) {
        const tc_core_point* p = tc_core_point_at(i);
        if (p == NULL || !p->installed) continue;
        const char* alias = k_points[i].alias != NULL ? k_points[i].alias : "?";
        int m = snprintf(names + used, sizeof names - used, "%s%s", used == 0 ? "" : ",", alias);
        if (m <= 0 || (size_t)m >= sizeof names - used) break;
        used += (size_t)m;
    }
    if (used == 0) {
        names[0] = '-';
        names[1] = '\0';
    }

    char line[1024];
    int n = snprintf(line, sizeof line,
                     "facility_main pid=%lu main_tid=%lu pe=0x%lx/0x%lx/0x%lx build_id=%lu "
                     "products=%u points=%u bound=%u installed=%u names=%s\n",
                     (unsigned long)GetCurrentProcessId(),
                     (unsigned long)agent_pump_main_tid(),
                     (unsigned long)probed->image_size, (unsigned long)probed->timestamp,
                     (unsigned long)probed->checksum, (unsigned long)k_points_build_id,
                     tc_core_product_count(), k_points_count, bound, installed, names);
    if (n <= 0 || (size_t)n >= sizeof line) return;
    append_line("facility_start.txt", line, (size_t)n);
}

/* ------------------------------------------------------------------- post */

typedef struct {
    void (*fn)(void*);
    void* arg;
    int owner;
} post_task;

/* tc_post 先把在途 +1 再入队：worker 出队时若产品已 disable，计数仍要归零，
   所以 leave 只能在这里做，不能挂在产品回调里。 */
static void post_trampoline(void* param) {
    post_task* t = (post_task*)param;
    t->fn(t->arg);
    tc_product_busy_leave((unsigned)t->owner);
    free(t);
}

int tc_post(tc_product* me, void (*fn)(void*), void* arg) {
    int owner = product_of(me);
    if (owner < 0 || fn == NULL) return TC_ERR_ARG;
    /* active 只在入队时判：入队之后 disable 也不丢，否则 arg 的释放责任就说不清了 */
    if (!tc_core_product_active((unsigned)owner)) return TC_ERR_PHASE;

    post_task* t = (post_task*)malloc(sizeof *t);
    if (t == NULL) return TC_ERR_QUEUE_FULL;
    t->fn = fn;
    t->arg = arg;
    t->owner = owner;

    tc_product_busy_enter((unsigned)owner);
    if (agent_worker_post(post_trampoline, t) != 0) {
        tc_product_busy_leave((unsigned)owner);
        free(t);
        return TC_ERR_QUEUE_FULL;
    }
    return TC_ERR_NONE;
}

/* ------------------------------------------------------------------ 查询 */

/* 产品级 active 必须同步给 attach 的启用位：handler 该不该跑是那边 `g_disabled` 决定的。
   只翻本层的 active 会得到一个很坏的中间态——tick 停了、handler 还在跑。
   遍历用的是 attach 自己那份绑定表的 `owner` 字段，所以这里不需要知道点表长什么样。 */
static void apply_active_to_points(unsigned product, int active) {
    (void)tc_dispatch_set_product_enabled((int)product, active);
}

int tc_facility_product_set_active(const char* name, int active) {
    if (active != 0 && active != 1) return TC_ERR_ARG;
    int index = tc_core_product_find(name);
    if (index < 0) return TC_ERR_ARG;
    if (tc_core_phase_get() != TC_PHASE_READY) return TC_ERR_PHASE;

    unsigned i = (unsigned)index;
    if (active) {
        /* 上一条命还没 stop 完就 enable，等于让迟到的 stop 拆掉刚重启的产品 */
        if (tc_core_product_stop_pending(i) != 0) return TC_ERR_BUSY;
        tc_core_product_set_active(i, 1);
        tc_core_product_set_state(i, TC_PRODUCT_RUNNING);
        apply_active_to_points(i, 1);
        return TC_ERR_NONE;
    }

    if (!tc_core_product_active(i)) return TC_ERR_NONE;
    tc_core_product_set_active(i, 0);
    tc_core_product_set_state(i, TC_PRODUCT_DISABLED);
    tc_core_product_set_stop_pending(i, 1);
    apply_active_to_points(i, 0);
    return TC_ERR_NONE;
}

const tc_config* tc_facility_config(void) { return tc_core_config(); }

int tc_facility_is_ready(void) { return tc_core_is_ready(); }

unsigned tc_facility_point_count(void) { return k_points_count; }

tc_point_state tc_point_state_of(tc_product* me, const char* alias) {
    if (product_of(me) < 0) return TC_STATE_NONE;
    int index = point_index(alias);
    if (index < 0) return TC_STATE_NONE;
    return tc_core_point_state((unsigned)index);
}

int tc_capture_flush(tc_product* me) {
    if (product_of(me) < 0) return TC_ERR_ARG;
    return agent_capture_flush() == 0 ? TC_ERR_NONE : TC_ERR_PHASE;
}

const char* tc_capture_path(tc_product* me) {
    if (product_of(me) < 0) return NULL;
    return agent_capture_path();
}

int tc_facility_verb_dispatch(const char* verb, const char* req, char* reply, size_t cap,
                              int* handled) {
    if (handled == NULL) return TC_ERR_ARG;
    *handled = 0;
    if (verb == NULL || req == NULL || reply == NULL) return TC_ERR_ARG;
    if (tc_core_product_count() == 0) return TC_ERR_PHASE;

    const tc_core_verb* entry = tc_core_verb_find(verb);
    if (entry == NULL) return TC_ERR_UNKNOWN_ALIAS;
    int owner = entry->owner;
    if (owner < 0 || (unsigned)owner >= tc_core_product_count()) return TC_ERR_ARG;
    if (!tc_core_product_active((unsigned)owner)) return TC_ERR_PHASE;
    *handled = 1;
    if (cap > entry->reply_cap) return TC_ERR_QUEUE_FULL;
    return entry->fn(req, reply, cap) == 0 ? TC_ERR_NONE : TC_ERR_PHASE;
}

/* ------------------------------------------------------- 启动 / 停止出口 */

static int fail_start(tc_start_result reason) {
    tc_core_phase_abort_start();
    return (int)reason;
}

__declspec(dllexport) int tc_facility_main(const tc_config* cfg) {
    if (cfg == NULL || cfg->cfg_path == NULL || cfg->cfg_path[0] == '\0') {
        return (int)TC_START_NO_CONFIG;
    }
    if (!tc_core_phase_try_claim_start()) return (int)TC_START_ALREADY_STARTED;
    if (k_points_count > TC_MAX_POINTS) return fail_start(TC_START_PRODUCTS);
    tc_core_points_reset();

    /* 1. 构建身份与主线程 */
    tc_pe_id probed;
    if (read_exe_pe_id(&probed) != 0) return fail_start(TC_START_BUILD_MISMATCH);
    if (!pe_id_equal(&probed, &k_points_pe_id)) return fail_start(TC_START_BUILD_MISMATCH);
    agent_pump_set_main_tid(find_main_thread());

    /* 2. cfg 拷贝：loader 那块内存调用返回后就释放了 */
    if (tc_core_config_set(cfg->cfg_path, cfg->flags) != 0) return fail_start(TC_START_NO_CONFIG);

    /* 3. 记录环（needs 判据要看它成不成） */
    (void)agent_capture_init(tc_core_config_path());

    /* 4. 两条队列 + worker：第 6 步（下面的 load_products + start 窗口）里就允许 tc_post，
       所以不能晚。两条队列各自 init —— `tc_post` 走 worker，`tc_call_submit` 走 pump。 */
    agent_pump_init();
    (void)agent_worker_init();

    /* 5. 只建管道：失败就一个 hook 都不装 */
    tc_core_set_ipc_up(ipc_pipe_open() == 0);
    if (!tc_core_ipc_up()) return fail_start(TC_START_IPC);

    /* 6. 产品 claim 窗口 */
    if (load_products() != 0) return fail_start(TC_START_PRODUCTS);
    unsigned product_count = tc_core_product_count();
    for (unsigned i = 0; i < product_count; ++i) {
        tc_core_product_set_state(i, TC_PRODUCT_DISABLED);
        tc_core_product_set_active(i, 0);
        const tc_product_desc* desc = tc_core_product_desc(i);
        if (!needs_satisfied(desc->needs)) continue;
        /* start 窗口内 active 视为 1：产品要能在这里 tc_post */
        tc_core_product_set_active(i, 1);
        if (desc->start == NULL || desc->start(tc_core_product_at(i)) != 0) {
            revoke_product((int)i);
            tc_core_product_set_active(i, 0);
            continue;
        }
        tc_core_product_set_state(i, TC_PRODUCT_STARTING);
    }

    /* 7. 设施自绑帧点 */
    for (unsigned i = 0; i < k_points_count && i < TC_MAX_POINTS; ++i) {
        if (k_points[i].kind != TC_POINT_FRAME) continue;
        tc_core_point* p = tc_core_point_at(i);
        p->owner = TC_OWNER_FACILITY;
        p->cap = TC_OBSERVE;
        p->handler = frame_handler;
        p->claimed = 1;
    }

    /* 8. 关闭 claim 窗口：此后 claim 恒失败。
       注意这里只改相位，**不**调 tc_dispatch_freeze：那个函数是「点表不再接受新绑定」，
       而 bind 是第 10 步的事。早先把它放在这里，结果每个点都在 bind 处回滚成 FAILED
       （§7 把冻结写在第 8 步、bind 写在第 10 步，而 dispatch 的冻结语义比 §8-1 说的宽）。 */
    tc_core_phase_set(TC_PHASE_FROZEN);

    /* 9~10. 装 detour 与 bind；call 点没 detour，单独走一遍 bind */
    for (unsigned i = 0; i < k_points_count && i < TC_MAX_POINTS; ++i) {
        tc_core_point* p = tc_core_point_at(i);
        if (!p->claimed) continue;
        HMODULE base = module_base(k_points[i].module);
        p->target = base != NULL ? (void*)((unsigned char*)base + (uintptr_t)k_points[i].rva)
                                 : NULL;
        if (p->cap == TC_CALL) {
            if (p->target != NULL) {
                p->next = p->target;
                if (!bind_point(i)) p->next = NULL;
            }
            continue;
        }
        (void)install_detour(i);
    }

    /* bind 全做完才真正冻结点表：再往后任何改动都是运行期改表，不存在。 */
    (void)tc_dispatch_freeze();

    /* 11. 点状态与产品计数 */
    for (unsigned i = 0; i < k_points_count && i < TC_MAX_POINTS; ++i) {
        tc_core_point* p = tc_core_point_at(i);
        int ready = p->installed || (p->cap == TC_CALL && p->next != NULL);
        p->state = ready ? TC_STATE_LIVE : TC_STATE_FAILED;
        if (!p->claimed) p->state = TC_STATE_CLAIMED;
        if (p->owner >= 0 && (unsigned)p->owner < product_count) {
            unsigned owner = (unsigned)p->owner;
            if (p->state == TC_STATE_LIVE) {
                tc_core_product_set_points_installed(
                    owner, tc_core_product_points_live(owner) + 1,
                    tc_core_product_points_failed(owner));
            } else if (p->state == TC_STATE_FAILED) {
                tc_core_product_set_points_installed(
                    owner, tc_core_product_points_live(owner),
                    tc_core_product_points_failed(owner) + 1);
            }
        }
    }

    /* 12. IPC 线程（表已冻结） */
    (void)ipc_thread_start();

    /* 13. READY */
    for (unsigned i = 0; i < product_count; ++i) {
        if (tc_core_product_state(i) == TC_PRODUCT_STARTING) {
            tc_core_product_set_state(i, TC_PRODUCT_RUNNING);
        }
    }
    tc_core_phase_set(TC_PHASE_READY);

    /* 14. 逐产品 ready；ok 只算本产品 */
    unsigned bound = 0;
    unsigned installed = 0;
    for (unsigned i = 0; i < k_points_count && i < TC_MAX_POINTS; ++i) {
        const tc_core_point* p = tc_core_point_at(i);
        if (p->claimed) bound += 1;
        if (p->installed) installed += 1;
    }
    for (unsigned i = 0; i < product_count; ++i) {
        int ok = tc_core_product_state(i) == TC_PRODUCT_RUNNING &&
                 tc_core_product_points_failed(i) == 0;
        const tc_product_desc* desc = tc_core_product_desc(i);
        if (desc->ready != NULL) desc->ready(tc_core_product_at(i), ok);
    }
    breadcrumb(&probed, bound, installed);
    return (int)TC_START_OK;
}

/* DETACH：进程正在拆，这里只做「环里的记录落盘」这一件事。停线程、关管道、调产品 stop 一概不碰
   —— 那些都要等别的线程（worker / IPC），而它们此刻可能已经随进程没了，等下去就是死锁；
   产品的静态状态也未必还完整。

   落盘必须调 flush 而不是只调 shutdown：capture 的 shutdown 只拆环，落盘是 flush 的职责，只调前者
   会让 spec §10 的「进程退出」这个时点变成空话。写不写得出来不管（(void)）：退出路径上报错只添噪声。 */
void tc_facility_detach(void) {
    if (tc_core_phase_get() == TC_PHASE_IDLE) return;
    (void)agent_capture_flush();
    agent_capture_shutdown();
}

int tc_facility_anchor(void) { return 1; }
