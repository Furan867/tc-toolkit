/* 调用游戏函数的离线判据（实现层）：入口是设施内部的 `tc_call_submit`，不是产品接口。
 *
 * 为什么产品侧没有这个入口：调用游戏函数只走外部协议（设计 §〇），产品内部不再提供调用入口。
 * 能力没消失 —— `ipc.cc` 的 `call` op 直调 `tc_call_submit`，所以这一层仍要测，只是被测符号从
 * 产品接口换成了内部函数。
 *
 * 为什么能离线测：`tc_call_submit` 在**调用者就是主线程**时直接同步执行，不绕队列。测试把主线程
 * id 设成自己，就把那条路径完整走到了 —— 不需要关键盘鼠标、不需要注入。
 *
 * 假「原函数」把前两个实参相加并返回：少搬一个实参、搬错寄存器、返回值被吃掉，结果都不是两数
 * 之和，所以每一条断言都能 FAIL。
 */
#include "invoke/call.hh"
#include "core/core_runtime.hh" /* agent_pump_set_main_tid：主线程 id 这一格在 core */
#include "attach/dispatch.hh"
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

/* 点索引由点表决定，不写死：写死一个数字就与生成器的点序绑在一起，换一次生成会悄悄测错点 */
static unsigned find_point(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return i;
    }
    return k_points_count; /* 越界哨兵 */
}

/* lea rax, [rcx + rdx] ; ret —— Win64 前两个实参在 rcx / rdx。 */static const unsigned char k_add_code[] = {
    0x48, 0x8D, 0x04, 0x11, /* lea rax, [rcx+rdx] */
    0xC3,                   /* ret */
};

int main(void) {
    /* 按别名找点，不写死下标：点表按别名排序生成，新增一个帧点就把下标挤一位，而写死的数字不会
       报错 —— 它只会让判据静默去测另一个点（手法同 dispatch_disable_test.c）。 */
    const unsigned point = find_point("frame.tick");
    if (point >= k_points_count) {
        fprintf(stderr, "point frame.tick not found\n");
        return 2;
    }
    CHECK(k_points_count > 1);
    CHECK(k_points[point].sig != NULL);

    /* 主线程 id = 自己：tc_call_submit 走同步路径，pump 没起也不会超时。 */
    agent_pump_set_main_tid((unsigned long)GetCurrentThreadId());

    unsigned char* page = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE,
                                                       PAGE_EXECUTE_READWRITE);
    if (page == NULL) {
        fprintf(stderr, "VirtualAlloc failed\n");
        return 2;
    }
    memcpy(page, k_add_code, sizeof k_add_code);
    FlushInstructionCache(GetCurrentProcess(), page, sizeof k_add_code);

    /* 先证明可执行页上的机器码真的在算加法：否则后面「等于两数之和」可能是设施自己编出来的。 */
    CHECK(((uint64_t(*)(uint64_t, uint64_t, uint64_t))page)(100, 23, 0) == 123);

    const char* alias = k_points[point].alias;
    const unsigned argc = k_points[point].sig->argc;

    /* ---- 1. 别名不存在：不造「调用时才发现不行」的语义 ---- */
    uint64_t ret = 0;
    CHECK(tc_call_submit(TC_OWNER_FACILITY, "no.such.point", NULL, 0, 1000, &ret) ==
          TC_ERR_UNKNOWN_ALIAS);
    CHECK(tc_call_submit(TC_OWNER_FACILITY, NULL, NULL, 0, 1000, &ret) == TC_ERR_ARG);

    /* ---- 2. 还没绑：有别名但没有原入口 ---- */
    CHECK(tc_call_submit(TC_OWNER_FACILITY, alias, NULL, 0, 1000, &ret) == TC_ERR_NOT_CALLABLE);

    /* ---- 3. 绑成 TC_CALL，next 指向假函数 ---- */
    tc_point_binding binding;
    memset(&binding, 0, sizeof binding);
    binding.sig = k_points[point].sig;
    binding.next = page;
    binding.cap = TC_CALL;
    binding.handler = NULL;
    binding.owner = TC_OWNER_FACILITY;
    CHECK(tc_dispatch_bind(point, &binding) == TC_ERR_NONE);

    /* ---- 4. nargs 超签名 ---- */
    uint64_t args[TC_MAX_ARGS + 1];
    memset(args, 0, sizeof args);
    CHECK(tc_call_submit(TC_OWNER_FACILITY, alias, args, argc + 1, 1000, &ret) == TC_ERR_ARG);

    /* ---- 5. 成功路径：实参真搬过去了，返回值真读回来了 ---- */
    args[0] = 100;
    args[1] = 23;
    ret = 0;
    CHECK(tc_call_submit(TC_OWNER_FACILITY, alias, args, argc, 1000, &ret) == TC_ERR_NONE);
    CHECK(ret == 123);

    /* ---- 6. ret 可以为 NULL ---- */
    CHECK(tc_call_submit(TC_OWNER_FACILITY, alias, args, argc, 1000, NULL) == TC_ERR_NONE);

    /* ---- 7. 冻结之后不能再绑 ---- */
    CHECK(tc_dispatch_freeze() == TC_ERR_NONE);
    CHECK(tc_dispatch_bind(point, &binding) == TC_ERR_PHASE);
    CHECK(tc_dispatch_frozen() == 1);

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("call_api_test: ok\n");
    return 0;
}
