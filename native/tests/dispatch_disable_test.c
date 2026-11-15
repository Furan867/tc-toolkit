/* product.disable 的机制判据：停用的点不再调 handler，但原实现照跑。不需要游戏，也不需要真 hook。
 *
 * 为什么只能离线验：真机上验不了 ——「disable 之后 handler 不该再跑」要求游戏**主动调**那个被 claim
 * 的点，而点表里除 frame.tick（设施自绑）之外的都挂在编译路径上，不改电路就不调。但这条链的后半截
 * 是纯机制：apply_active_to_points → tc_dispatch_set_enabled(pt, 0) → tc_dispatch 里
 * bypass = g_disabled[pt] → 跳过 call_handler。这里直接从 tc_dispatch_set_enabled 切进去。
 *
 * 要害是「停用只停 handler，不停原实现」：停用如果把原实现也停了，产品一 disable 游戏就编不动
 * 电路 —— 那不是少采点数据，是把功能弄坏。所以第 3 段判的是绕过 handler 之后返回值**仍然**正确。
 *
 * 假原函数放在自建可执行页上（手法同 thunk_abi_test）：它是 sim.rotl 的形状
 * （签名 1i8_1i4_i8，(i64, i32) -> i64），算循环左移。选它是因为结果对输入敏感 —— 原实现少跑一次、
 * 实参搬错槽、返回值被吃掉，都拿不到那个值，而没有一条断言会空过。
 */
#include "attach/dispatch.hh"
#include "attach/points.h"
#include "attach/thunk_abi.h"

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

/* 假原函数：(x, n) -> rotl64(x, n)。Win64 前两个实参在 rcx / edx。
 *   mov rax, rcx   ; 值
 *   mov ecx, edx   ; rol 的位数只能放在 cl
 *   rol rax, cl
 *   ret
 * 写机器码而不是 C 函数：它只该经 binding.next 被调到，是「原实现」的替身。 */
static const unsigned char k_rotl_code[] = {
    0x48, 0x89, 0xC8, /* mov rax, rcx */
    0x89, 0xD1,       /* mov ecx, edx */
    0x48, 0xD3, 0xC0, /* rol rax, cl */
    0xC3,             /* ret */
};

/* 高位与低位都有 1、高字节非零：移位方向或位数错了结果就变，且结果不可能是 0（c.ret 的初值） */
#define ROTL_X 0x0123456789ABCDEFull
#define ROTL_N 8
#define ROTL_EXPECTED 0x23456789ABCDEF01ull

/* 观察型 handler：什么都不做 —— dispatch 于是补调原实现，返回值只能来自假原函数。这样「handler
 * 有没有被调」与「原实现有没有跑」在同一段里分得开。 */
static unsigned g_handler_calls;

static void count_calls(tc_call* call) {
    (void)call;
    g_handler_calls += 1;
}

/* 点的索引由点表决定，不写死：写死一个数字就与生成器的点序绑在一起，换一次生成会悄悄测错点 */
static unsigned find_point(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return i;
    }
    return k_points_count; /* 越界哨兵 */
}

int main(void) {
    const unsigned point = find_point("sim.rotl");
    if (point >= k_points_count) {
        fprintf(stderr, "point sim.rotl not found\n");
        return 2;
    }
    const tc_sig* sig = k_points[point].sig;
    if (sig == NULL) {
        fprintf(stderr, "point sim.rotl has no sig\n");
        return 2;
    }
    /* 假原函数读 rcx（i64）与 edx（i32）：签名变成别的形状它就不再是 sim.rotl 的替身 */
    CHECK(sig->argc == 2);
    CHECK(sig->ret == TC_INT);
    CHECK(sig->ret_width == 8);
    CHECK(sig->width[0] == 8 && sig->width[1] == 4);

    unsigned char* page = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE,
                                                       PAGE_EXECUTE_READWRITE);
    if (page == NULL) {
        fprintf(stderr, "VirtualAlloc failed\n");
        return 2;
    }
    memcpy(page, k_rotl_code, sizeof k_rotl_code);
    FlushInstructionCache(GetCurrentProcess(), page, sizeof k_rotl_code);

    /* 先证明可执行页上的机器码真的在算循环左移：否则后面「返回值正确」可能是设施自己编出来的 */
    CHECK(((uint64_t (*)(uint64_t, int))page)(ROTL_X, ROTL_N) == ROTL_EXPECTED);

    tc_point_binding binding;
    memset(&binding, 0, sizeof binding);
    binding.sig = sig;
    binding.next = page; /* 现实里是 trampoline，这里直接是可执行页 */
    binding.cap = TC_OBSERVE;
    binding.handler = count_calls;
    /* owner 只决定 call_handler 要不要记在途计数（产品索引才记）。本判据测启用位，不把 pump 的
     * 状态拉进来，所以用设施 owner。 */
    binding.owner = TC_OWNER_FACILITY;

    uint64_t params[2] = { ROTL_X, (uint64_t)ROTL_N };
    CHECK(tc_dispatch_hits(point) == 0); /* 新进程，这个点还没被调过 */

    /* ---- 1. 绑上去 ---- */
    CHECK(tc_dispatch_bind(point, &binding) == TC_ERR_NONE);

    /* ---- 2. 没停用：handler 被调 1 次、hits 涨 1、返回值是假原函数算的 ---- */
    CHECK(tc_dispatch(point, params) == ROTL_EXPECTED);
    CHECK(g_handler_calls == 1);
    CHECK(tc_dispatch_hits(point) == 1);

    /* ---- 3. 停用：handler 不进，但原实现照跑（返回值仍然是它算的） ---- */
    CHECK(tc_dispatch_set_enabled(point, 0) == TC_ERR_NONE);
    CHECK(tc_dispatch(point, params) == ROTL_EXPECTED);
    CHECK(g_handler_calls == 1);         /* 没涨 */
    CHECK(tc_dispatch_hits(point) == 1); /* 也没涨：hits 只数真进 handler 的那一次 */

    /* ---- 4. 重新启用：handler 回来，hits 继续涨 ---- */
    CHECK(tc_dispatch_set_enabled(point, 1) == TC_ERR_NONE);
    CHECK(tc_dispatch(point, params) == ROTL_EXPECTED);
    CHECK(g_handler_calls == 2);
    CHECK(tc_dispatch_hits(point) == 2);

    /* ---- 5. 启用位只有 0/1：别的值算参数错，且不许顺手把这个点改掉 ---- */
    CHECK(tc_dispatch_set_enabled(point, 2) == TC_ERR_ARG);
    CHECK(tc_dispatch(point, params) == ROTL_EXPECTED);
    CHECK(g_handler_calls == 3); /* 还是启用的 */

    VirtualFree(page, 0, MEM_RELEASE);
    if (g_failures != 0) {
        fprintf(stderr, "dispatch_disable_test FAILED: %d\n", g_failures);
        return 1;
    }
    puts("dispatch_disable_test: ok");
    return 0;
}
