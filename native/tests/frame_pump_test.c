/* 两个帧点的离线判据：`frame.pump`（主菜单与编辑器每帧都到）加进来之后的两条语义。
 *
 * 1. `pump_ready` 判「**任一**帧点 LIVE」。原来是「第一个 FRAME 点 LIVE」，只有一个帧点时看不出；
 *    两个之后，`frame.pump` 装上而 `frame.tick` 失败（或反过来）时，第一个点的状态不再代表泵会转，
 *    于是跨线程 tc_call_submit 会被误判成 TC_ERR_PHASE，或者反过来投进没人取的队列等满超时。
 * 2. 一道主循环可能命中两个帧点。没有同帧守卫，同一帧会推进两遍：产品 tick 翻倍，而 `stop` 的
 *    「至少晚一帧」（disable 当帧不调、下一帧调）被第二次调用当场吃掉 —— 它变成 disable 的同帧调用。
 *
 * 为什么能离线测：两条判据的分界都在设施自己身上，不看游戏。「任一 LIVE」的判据由
 * `tc_call_frame_ready` 暴露，帧点表与生成物 thunk 都在进程里，同帧守卫由
 * `tc_facility_frame_advance(now_ms)` 暴露。所以这里不需要注入、不需要真 hook。
 * 真机要验的那部分（主菜单里泵真在转）验不了：它要求游戏跑到主菜单，而那是 GUI 状态。
 *
 * 末段的 `tc_call_submit` 走的是生产路径的 `pump_ready`：一个帧点都没 LIVE 时必须立刻回
 * TC_ERR_PHASE，而不是把调用投进队列等满 10 秒。它顺带钉住「seam 就是生产路径用的那个」——
 * 如果实现里留下两套判据，最后一段就会挂。
 */
#include "invoke/call.hh"
#include "core/core_runtime.hh"
#include "attach/dispatch.hh"
#include "lifecycle/lifecycle_internal.hh"
#include "attach/points.h"
#include "invoke/pump.hh"

#include <windows.h>

#include <stdio.h>
#include <string.h>

static int g_failures;

static void check(int ok, const char* what, int line) {
    if (ok) return;
    fprintf(stderr, "FAIL line %d: %s\n", line, what);
    g_failures += 1;
}

#define CHECK(cond) check((cond) != 0, #cond, __LINE__)

/* 生成物没有头（thunk 只被点表取地址，按 thunks_gen.c 里的定义自己声明一份）。
   签名对不上就是链接期/运行期的锅，所以必须与原定义逐字相同。 */
void     tc_pt_frame_pump(void);
uint64_t tc_pt_frame_tick(void* a0, void* a1, int a2);

/* 帧点个数上限：点表里带 kind=FRAME 的别名不会多到需要动态分配，8 已经比现实多一个量级 */
#define FRAME_POINTS_MAX 8u

static unsigned find_point(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return i;
    }
    return k_points_count; /* 越界哨兵 */
}

/* 帧点索引，按点名表序（服务端生成时按别名排序）收集一遍：判据不该假定谁是第几个 */
static unsigned g_frame_points[FRAME_POINTS_MAX];
static unsigned g_frame_count;

static void collect_frame_points(void) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].kind != TC_POINT_FRAME) continue;
        if (g_frame_count == FRAME_POINTS_MAX) { /* 没地儿放了就说一声，不静默漏点 */
            fprintf(stderr, "more than %u frame points\n", FRAME_POINTS_MAX);
            g_failures += 1;
            return;
        }
        g_frame_points[g_frame_count++] = i;
    }
}

/* ---- 1. 点表形状：新点在、是 FRAME、定位与签名是「void(void)」 ---- */
static void check_point_table(void) {
    const unsigned pump = find_point("frame.pump");
    CHECK(pump < k_points_count);
    if (pump >= k_points_count) return;

    const tc_point* pt = &k_points[pump];
    /* RVA 与序言是「这个别名指的就是那个函数」的唯一证据：名字随游戏更新变，RVA 不认名字。 */
    CHECK(pt->module == TC_MOD_EXE);
    CHECK(pt->kind == TC_POINT_FRAME);
    CHECK(pt->rva == 0x27bf70u);
    CHECK(pt->prologue_len == 5);
    CHECK(pt->sig != NULL);
    if (pt->sig != NULL) {
        CHECK(pt->sig->argc == 0);
        CHECK(pt->sig->ret == TC_VOID);
    }
    CHECK(strcmp(pt->alias, "frame.pump") == 0);
}

/* ---- 2. 「任一帧点 LIVE」：第一个不是、第二个是，也得算会转 ---- */
static unsigned g_live_at;   /* 只让这一个帧点 LIVE；>= g_frame_count 表示一个都不 LIVE */
static unsigned g_live_count; /* 让前 N 个帧点 LIVE */

static int live_predicate(unsigned index) {
    if (g_live_count != 0) {
        for (unsigned k = 0; k < g_live_count && k < g_frame_count; ++k) {
            if (g_frame_points[k] == index) return 1;
        }
        return 0;
    }
    return g_live_at < g_frame_count && g_frame_points[g_live_at] == index;
}

static void check_frame_ready(void) {
    /* 先钉住前提：两个帧点是这条判据存在的原因。只剩一个就说明 frame.pump 又从表里掉了
       （生成器不会喊，它只是少产一个点）。 */
    CHECK(g_frame_count >= 2);

    g_live_count = 0;
    for (unsigned k = 0; k < g_frame_count; ++k) {
        g_live_at = k; /* 只有第 k 个帧点 LIVE */
        CHECK(tc_call_frame_ready(live_predicate) == 1);
    }

    g_live_at = g_frame_count; /* 一个都不 LIVE */
    CHECK(tc_call_frame_ready(live_predicate) == 0);

    g_live_count = 1; /* 只有第一个 LIVE，其余失败 */
    CHECK(tc_call_frame_ready(live_predicate) == 1);

    g_live_count = g_frame_count; /* 全 LIVE */
    CHECK(tc_call_frame_ready(live_predicate) == 1);
    g_live_count = 0;

    CHECK(tc_call_frame_ready(NULL) == 0);
}

/* ---- 3. 同帧守卫：同一毫秒命中两个帧点，泵只转一次 ---- */

/* 帧 handler 的主体：两个帧点都指向它，用同一个 now_ms 判「本帧已推进过」 */
static uint64_t g_drive_ms;
static unsigned g_drive_advanced;

static void drive_handler(tc_call* c) {
    (void)c; /* 不调 tc_call_next：dispatch 的 OBSERVE 分支会补调，原实现照跑 */
    if (tc_facility_frame_advance(g_drive_ms)) g_drive_advanced += 1;
}

/* 假原实现：void/void 与 (ptr,ptr,int)->bool 两种签名都只 `xor eax,eax; ret`。
   判据不看它的返回值，只要它是可执行、不改任何状态的替身。 */
static const unsigned char k_nop_code[] = {
    0x31, 0xC0, /* xor eax, eax */
    0xC3,       /* ret */
};

static unsigned g_task_runs;

static void count_task(void* arg) {
    (void)arg;
    g_task_runs += 1;
}

static void check_same_frame_guard(void) {
    unsigned char* page = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE,
                                                       PAGE_EXECUTE_READWRITE);
    if (page == NULL) {
        fprintf(stderr, "VirtualAlloc failed\n");
        g_failures += 1;
        return;
    }
    memcpy(page, k_nop_code, sizeof k_nop_code);
    FlushInstructionCache(GetCurrentProcess(), page, sizeof k_nop_code);

    /* 像设施启动第 7 步那样，把每个帧点都自绑成观察型 */
    for (unsigned k = 0; k < g_frame_count; ++k) {
        tc_point_binding binding;
        memset(&binding, 0, sizeof binding);
        binding.sig = k_points[g_frame_points[k]].sig;
        binding.next = page;
        binding.cap = TC_OBSERVE;
        binding.handler = drive_handler;
        binding.owner = TC_OWNER_FACILITY;
        CHECK(tc_dispatch_bind(g_frame_points[k], &binding) == TC_ERR_NONE);
    }

    /* 判据用 thunk，不直接调 tc_dispatch：thunk 里内嵌的 point_index 是生成物的常量，
       走它才同时验「两个别名各指向自己的槽」。 */
    const unsigned pump = find_point("frame.pump");
    const unsigned tick = find_point("frame.tick");
    if (pump >= k_points_count || tick >= k_points_count) {
        VirtualFree(page, 0, MEM_RELEASE);
        return;
    }

    /* ---- 3.1 同一毫秒：两个帧点各命中一次，泵只推进一次 ---- */
    g_drive_ms = 7000;
    g_drive_advanced = 0;
    g_task_runs = 0;
    const uint64_t ticks_before = agent_pump_ticks();
    /* 排队一个任务：如果同帧没守住，第二次推进会把它取走，g_task_runs 会变 2 */
    CHECK(agent_pump_post(count_task, NULL) == 0);

    tc_pt_frame_pump();
    CHECK(g_drive_advanced == 1);
    tc_pt_frame_tick(NULL, NULL, 0); /* 同一毫秒的第二个帧点 */
    CHECK(g_drive_advanced == 1);    /* 没推进第二次 */

    CHECK(agent_pump_ticks() == ticks_before + 1);
    CHECK(g_task_runs == 1); /* 任务只被取走一次 */

    /* ---- 3.2 下一毫秒：正常推进，队列继续被取 ---- */
    g_drive_ms = 7001;
    CHECK(agent_pump_post(count_task, NULL) == 0);
    tc_pt_frame_tick(NULL, NULL, 0);
    CHECK(g_drive_advanced == 2);
    CHECK(agent_pump_ticks() == ticks_before + 2);
    CHECK(g_task_runs == 2);

    /* ---- 3.3 同一毫秒内的第三个命中也不推进 ---- */
    tc_pt_frame_pump();
    CHECK(g_drive_advanced == 2);

    VirtualFree(page, 0, MEM_RELEASE);
}

/* ---- 4. 生产路径：一个帧点都没 LIVE 时，tc_call_submit 立刻拒绝，不排队等满超时 ---- */

/* 设一个不等于自己的「主线程 id」：tc_call_submit 于是走投递分支，pump_ready 就在那条路上。
   它之后立刻就该回 TC_ERR_PHASE；若它开始等队列，这段会挂住并暴露成超时。 */
static void check_submit_uses_seam(void) {
    agent_pump_set_main_tid((unsigned long)GetCurrentThreadId() + 1u);
    const unsigned pump = find_point("frame.pump");
    if (pump >= k_points_count) return;

    uint64_t ret = 0;
    /* 设施状态的默认值是 TC_STATE_NONE（这份进程里没起过设施），也就是「没有帧点 LIVE」 */
    CHECK(tc_call_submit(TC_OWNER_FACILITY, "frame.pump", NULL, 0, 1000, &ret) == TC_ERR_PHASE);
    CHECK(ret == 0);
}

int main(void) {
    collect_frame_points();
    check_point_table();
    check_frame_ready();
    check_same_frame_guard();
    check_submit_uses_seam();

    if (g_failures != 0) {
        fprintf(stderr, "frame_pump_test FAILED: %d\n", g_failures);
        return 1;
    }
    puts("frame_pump_test: ok");
    return 0;
}
