/* tc_invoke 的离线判据：把点表与 detour 换成自建可执行页，走「主线程同步路径」而不起 pump。
 *
 * 为什么能离线测：设施的 tc_invoke 在**调用者就是主线程**时直接同步执行，不绕队列。测试把主线程
 * id 设成自己，就把那条路径完整走到了 —— 不需要关键盘鼠标、不需要注入。
 *
 * 假「原函数」把前两个实参相加并返回：少搬一个实参、搬错寄存器、返回值被吃掉，结果都不是两数
 * 之和，所以每一条断言都能 FAIL。
 */
#include "call.h"
#include "dispatch.h"
#include "points.h"
#include "pump.h"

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

/* lea rax, [rcx + rdx] ; ret —— Win64 前两个实参在 rcx / rdx。 */
static const unsigned char k_add_code[] = {
    0x48, 0x8D, 0x04, 0x11, /* lea rax, [rcx+rdx] */
    0xC3,                   /* ret */
};

int main(void) {
    CHECK(k_points_count > 1);
    CHECK(k_points[0].alias != NULL);
    CHECK(k_points[0].sig != NULL);

    /* 主线程 id = 自己：tc_invoke 走同步路径，pump 没起也不会超时。 */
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

    const char* alias = k_points[0].alias;
    const unsigned argc = k_points[0].sig->argc;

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
    binding.sig = k_points[0].sig;
    binding.next = page;
    binding.cap = TC_CALL;
    binding.handler = NULL;
    binding.owner = TC_OWNER_FACILITY;
    CHECK(tc_dispatch_bind(0, &binding) == TC_ERR_NONE);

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
    CHECK(tc_dispatch_bind(0, &binding) == TC_ERR_PHASE);
    CHECK(tc_dispatch_frozen() == 1);

    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("call_api_test: ok\n");
    return 0;
}
