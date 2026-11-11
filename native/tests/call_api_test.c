/* call 能力的离线判据：tc_call_new / tc_call_set_int / tc_call_invoke / tc_call_ret / tc_call_free
 * 全走一遍，不碰游戏、不注入、不读进程内存。
 *
 * 真机上这几条路径的后果是「外部调用点错人 / 传坏实参把游戏写崩」，只有点一次 UI 是发现不了的，
 * 所以在这里把点表与 detour 的那一段换成自建可执行页：假的「原函数」把前两个实参相加并返回。
 * 走的是产品的真路径 —— tc_dispatch_bind 把 0 号点（frame.tick）绑成 TC_CALL（call 点不装 detour，
 * 只由 tc_call_invoke 发起）→ tc_call_invoke → invoke_original → 假原函数。
 *
 * 每条断言都要能 FAIL：写死 invoke 的返回值、去掉 set_int 的越界检查、漏掉 invoke 的
 * point_binding 判空，都会让下面某一条变红（见 docs/notes 里的反向验证）。
 */
#include "dispatch.h"
#include "points.h"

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

/* 假原函数：lea rax, [rcx + rdx] ; ret —— Win64 前两个实参在 rcx / rdx，返回值和 rax 原样交给
 * tc_call_invoke。故意只做加法，于是「实参真被搬过去、返回值真被读回来」在数值上直接可见：
 * 少搬一个实参、搬错寄存器、返回值被吃掉，得到的结果都不是两数之和。 */
static const unsigned char k_add_code[] = {
    0x48, 0x8D, 0x04, 0x11, /* lea rax, [rcx+rdx] */
    0xC3,                   /* ret */
};

int main(void) {
    /* 0 号点是 frame.tick、1 号点有别名可拿：判据里两个下标都用到，先钉住前提。 */
    CHECK(k_points_count > 1);
    CHECK(k_points[0].alias != NULL && strcmp(k_points[0].alias, "frame.tick") == 0);
    CHECK(k_points[1].alias != NULL);
    CHECK(k_points[0].sig != NULL && k_points[0].sig->argc == 3);

    unsigned char* page = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE,
                                                      PAGE_EXECUTE_READWRITE);
    if (page == NULL) {
        fprintf(stderr, "VirtualAlloc failed\n");
        return 2;
    }
    memcpy(page, k_add_code, sizeof k_add_code);
    FlushInstructionCache(GetCurrentProcess(), page, sizeof k_add_code);

    /* 先证明可执行页上的机器码真的在算加法：否则后面「等于两数之和」可能是 tc_call_invoke
     * 自己编出来或者空过。 */
    CHECK(((uint64_t(*)(uint64_t, uint64_t, uint64_t))page)(100, 23, 0) == 123);

    /* ---- 1. 别名不存在：直接回 NULL，不造「调用时才发现不行」的句柄 ---- */
    CHECK(tc_call_new("no.such.point") == NULL);
    CHECK(tc_call_new(NULL) == NULL);
    CHECK(tc_call_new("") == NULL);

    /* ---- 2. 没绑定的点：句柄造得出来（别名与签名都在点表里），invoke 回 2、不崩 ---- */
    tc_call* unbound = tc_call_new(k_points[1].alias);
    CHECK(unbound != NULL);
    CHECK(tc_call_invoke(unbound) == 2);
    /* invoke 失败，ret 没被写过：合同说没 invoke 过一律回 0。 */
    CHECK(tc_call_ret(unbound) == 0);
    tc_call_free(unbound);

    /* ---- 3. 绑定 0 号点并调用：返回值就是假原函数算出来的和 ---- */
    tc_point_binding binding;
    memset(&binding, 0, sizeof binding);
    binding.sig = k_points[0].sig; /* 与 tc_call_new 取的是同一份签名：argc = 3 */
    binding.next = page;           /* 现实里是 trampoline，这里直接是可执行页 */
    binding.cap = TC_CALL;
    binding.handler = NULL; /* call 点不用 handler */
    CHECK(tc_dispatch_bind(0, &binding) == 3);

    tc_call* c = tc_call_new("frame.tick");
    CHECK(c != NULL);

    tc_call_set_int(c, 0, 100);
    tc_call_set_int(c, 1, 23);
    CHECK(tc_call_invoke(c) == 0);
    CHECK(tc_call_ret(c) == 123);

    /* 再改一次第 0 个实参：结果必须跟着变 —— 否则上一条「等于 123」可能是常量，不是真搬过去的
     * 实参。 */
    tc_call_set_int(c, 0, 200);
    CHECK(tc_call_invoke(c) == 0);
    CHECK(tc_call_ret(c) == 223);

    /* ---- 4. 越界实参是空操作：argc = 3，下标 3（刚好越界）/ 99 / -1 都不许写进去 ---- */
    tc_call_set_int(c, 3, -1);
    tc_call_set_ptr(c, 3, page);
    tc_call_set_int(c, 99, -1);
    tc_call_set_ptr(c, 99, page);
    tc_call_set_int(c, -1, -1);
    tc_call_set_ptr(c, -1, page);
    /* 近处越界（3 / 99）踩的是堆里的空白或别人的块，从返回值上看不出来 —— 它只是「合同说没写」，
       判不了真假。真正能搮住这一行检查的是远处越界：检查没了就会写到堆外几 GB，当场 AV、进程
       带非 0 退出，不能静默通过。下标 3 / 99 那两笔保留，因为它们是合同的字面说法。 */
    tc_call_set_int(c, 1 << 30, -1);
    tc_call_set_ptr(c, 1 << 30, page);
    CHECK(tc_call_invoke(c) == 0);
    CHECK(tc_call_ret(c) == 223);

    /* 换成刚 new 出来的句柄也一样：默认实参全 0，越界那一笔不许污染相邻的那两个。 */
    tc_call* fresh = tc_call_new("frame.tick");
    CHECK(fresh != NULL);
    tc_call_set_int(fresh, k_points[0].sig->argc, -1); /* 恰好一格越界 */
    tc_call_set_int(fresh, 0, 7);
    tc_call_set_int(fresh, 1, 5);
    CHECK(tc_call_invoke(fresh) == 0);
    CHECK(tc_call_ret(fresh) == 12);

    /* ---- 5. NULL 句柄：invoke 回 1、ret 回 0、set_* 与 free 不崩（合同里写死的几档） ---- */
    tc_call_set_int(NULL, 0, 1); /* 不写内存；漏了判空就是 AV，跑不下来 */
    tc_call_set_ptr(NULL, 0, page);
    CHECK(tc_call_invoke(NULL) == 1);
    CHECK(tc_call_ret(NULL) == 0);
    tc_call_free(NULL);

    /* ---- 6. free：只验证不崩；之后不再碰 c / fresh（use-after-free 是测试自己的锅） ---- */
    tc_call_free(fresh);
    tc_call_free(c);

    /* 释放后调用路径仍然只是「没绑定 → 2」以外的正常状态：设施没被这两次 free 搅乱，
     * 再 new 一个照样能调。 */
    tc_call* again = tc_call_new("frame.tick");
    CHECK(again != NULL);
    tc_call_set_int(again, 0, 1);
    tc_call_set_int(again, 1, 2);
    CHECK(tc_call_invoke(again) == 0);
    CHECK(tc_call_ret(again) == 3);
    tc_call_free(again);

    VirtualFree(page, 0, MEM_RELEASE);
    if (g_failures != 0) {
        fprintf(stderr, "call_api_test FAILED: %d\n", g_failures);
        return 1;
    }
    puts("ALL PASS");
    return 0;
}
