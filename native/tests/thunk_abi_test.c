/* thunk 返回值掩码的离线判据：不需要游戏，也不需要真 hook。
 *
 * 钉的是 thunk_abi.h 合同 2 那一条：窄返回值的高位必须由 thunk 清掉。真机上它的后果是
 * 「所有 UI 按钮都被当成正被点击、菜单点不动」，而这种 bug 只靠点菜单发现不可接受。
 *
 * 做法是把坑造出来：自建可执行页上的假原函数**故意**把 rax 高 56 位写成全 1、只写正确的
 * al，于是「thunk 掩了没掩」在返回值上直接可见。走的是产品的真路径——
 * tc_dispatch_bind 登记 0 号点（frame.tick）→ tc_pt_frame_tick（生成物）→ tc_dispatch →
 * tc_call_next → invoke_original → 假原函数。
 *
 * observe 且 handler 什么都不做时，dispatch 会补调原实现（dispatch.cc 的 TC_OBSERVE 分支），
 * 所以这里不需要真的写一个「记录」handler。handler 不能传 NULL：tc_dispatch_bind 对
 * 非 CALL 点拒收 NULL handler（返回 2、不登记），那不成了测 dispatch 的入参校验，而不是测掩码。
 */
#include "attach/dispatch.hh"
#include "attach/points.h"

#include <windows.h>

#include <stdio.h>
#include <string.h>

/* 生成物没有头（thunk 只被点表取地址），按 thunks_gen.c 里的定义自己声明一份。
 * 签名对不上就是链接期/运行期的锅，所以它必须与原定义逐字相同。 */
extern uint64_t tc_pt_frame_tick(void* a0, void* a1, int a2);

static int g_failures;

static void check(int ok, const char* what, int line) {
    if (ok) return;
    fprintf(stderr, "FAIL line %d: %s\n", line, what);
    g_failures += 1;
}

#define CHECK(cond) check((cond) != 0, #cond, __LINE__)

/* frame.tick 的签名（2p_1i4_i1）：argc = 3、返回 int。不与 k_points 共用是为了让这份判据
 * 只依赖「0 号点是谁」这一条（见下面 alias 断言），不随生成器的签名表漂移。 */
static const tc_sig k_frame_tick_sig = {
    .argc = 3,
    .ret = TC_INT,
    .kind = {TC_PTR, TC_PTR, TC_INT},
    .width = {8, 8, 4},
};

/* observe 的 handler：什么都不做 —— 不动返回值，dispatch 于是补调原实现。 */
static void observe_nothing(tc_call* call) { (void)call; }

/* 点索引由点表决定，不写死：写死一个数字就与生成器的点序绑在一起，换一次生成会悄悄测错点 */
static unsigned find_point(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return i;
    }
    return k_points_count; /* 越界哨兵 */
}

/* 假原函数返回值的形状：低 8 位是 al 里的正确值，其余全 1。DIRTY_MASK 除了低 8 位之外
 * 全是 1 —— 「thunk 该清掉的那部分」。 */
#define DIRTY_MASK 0xFFFFFFFFFFFFFF00ull
#define LOW_BYTE 0x01u

/* 假原函数：mov rax, -255（= 0xFFFFFFFFFFFFFF01）; ret —— 只有 al 是对的。 */
static const unsigned char k_dirty_code[] = {
    0x48, 0xC7, 0xC0, 0x01, 0xFF, 0xFF, 0xFF, /* mov rax, 0xFFFFFFFFFFFFFF01 */
    0xC3,                                     /* ret */
};

int main(void) {
    /* 按别名找点，不写死下标：点表是按别名排序生成的，新增一个帧点就会把所有人的下标挤一位，
       而写死的数字不会报错 —— 它只会让判据静默去测另一个点（手法同 dispatch_disable_test.c）。 */
    const unsigned point = find_point("frame.tick");
    if (point >= k_points_count) {
        fprintf(stderr, "point frame.tick not found\n");
        return 2;
    }
    /* 0 号点是 frame.tick：thunk 里内嵌的 point_index 是常量 0，这里绑错点就测不到那条路径。 */
    CHECK(k_points_count > 0);
    CHECK(k_points[point].sig != NULL);

    unsigned char* page = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE,
                                                       PAGE_EXECUTE_READWRITE);
    if (page == NULL) {
        fprintf(stderr, "VirtualAlloc failed\n");
        return 2;
    }
    memcpy(page, k_dirty_code, sizeof k_dirty_code);
    FlushInstructionCache(GetCurrentProcess(), page, sizeof k_dirty_code);

    /* 先证明坑真的存在：直接调假原函数，rax 高位必须脏。否则下面「被清掉」可能是假原函数
     * 本来就没写脏，测试会空过。 */
    uint64_t raw = ((uint64_t (*)(void))page)();
    CHECK(raw == (DIRTY_MASK | LOW_BYTE));

    tc_point_binding binding;
    memset(&binding, 0, sizeof binding);
    binding.sig = &k_frame_tick_sig;
    binding.next = page; /* 现实里是 trampoline，这里直接是可执行页 */
    binding.cap = TC_OBSERVE;
    binding.handler = observe_nothing;
    CHECK(tc_dispatch_bind(point, &binding) == TC_ERR_NONE);

    uint64_t ret = tc_pt_frame_tick(NULL, NULL, 0);

    /* 判据本体：高位全 0，al 是原函数写的那个值。 */
    CHECK((ret & DIRTY_MASK) == 0);
    CHECK((ret & 0xFFull) == LOW_BYTE);

    /* 原实现确实被执行过一次（走的是 tc_call_next，不是 dispatch 自己编的返回值）。 */
    CHECK(tc_dispatch_hits(point) == 1);

    VirtualFree(page, 0, MEM_RELEASE);
    if (g_failures != 0) {
        fprintf(stderr, "thunk_abi_test FAILED: %d\n", g_failures);
        return 1;
    }
    puts("ALL PASS");
    return 0;
}
