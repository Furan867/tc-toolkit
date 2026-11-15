/* facility_probe：最小的「产品 dll」，也是验收样例 —— 它证明「产品是编译期常量」这条链在进程里
 * 真能装上 hook，而且产品侧没有一行装配代码。
 *
 * 与 v2 的差别就是验收本身：这里不再 import capture.hh / pump.hh / ipc.hh，不再自己起子设施，
 * 也不再写 DllMain（TC_PRODUCTS 展开它）。产品只依赖 facility.h 一个头。
 *
 * 每一步的返回值都写进固定路径的 log：验收是读那个文件，不看返回值猜。
 */
#include "facility.h"

#include <windows.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

/* 固定路径，不跟 loader 给的 cfg 走：验收要知道去哪看文件，而「日志路径怎么来」不该成为
   被验证项的一部分。 */
#define PROBE_LOG_PATH "C:\\Users\\Furan\\AppData\\Local\\Temp\\probe-breadcrumb.log"

/* 一行一次 open/append/close：探针不做缓冲，崩在 handler 里也要留下之前那几行。 */
static void probe_log(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof line) return;

    HANDLE file = CreateFileA(PROBE_LOG_PATH, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    (void)WriteFile(file, line, (DWORD)n, &written, NULL);
    CloseHandle(file);
}

/* 签名见 points_gen.c：sim.preorder 是 8 个指针，sim.parse_state 是 ptr,int,int,ptr。 */
static void on_preorder(tc_call* c) {
    probe_log("hit sim.preorder a0=%p a1=%p\n", tc_arg_ptr(c, 0), tc_arg_ptr(c, 1));
    tc_call_next(c);
}

static void on_parse_state(tc_call* c) {
    /* 第 2 个实参在签名里是 int，这里仍用 tc_arg_ptr 打槽位值：只看它是多少、在不在变，
       不当指针解引用。 */
    probe_log("hit sim.parse_state a0=%p a1=%p\n", tc_arg_ptr(c, 0), tc_arg_ptr(c, 1));
    tc_call_next(c);
}

static int probe_start(tc_product* me) {
    probe_log("probe start\n");
    struct {
        const char*   alias;
        tc_capability cap;
        void (*fn)(tc_call*);
    } claims[] = {
        {"sim.preorder", TC_OBSERVE, on_preorder},
        {"sim.parse_state", TC_OBSERVE, on_parse_state},
        /* 两个纯函数点：TC_CALL 不装 detour，也不该有 handler —— call 模式从不走 handler，
           设施定成 fn 传 NULL。 */
        {"sim.rotl", TC_CALL, NULL},
        {"sim.max", TC_CALL, NULL},
    };

    for (size_t i = 0; i < sizeof claims / sizeof claims[0]; ++i) {
        int rc = tc_claim_point(me, claims[i].alias, claims[i].cap, claims[i].fn);
        probe_log("claim %s=%d\n", claims[i].alias, rc);
        /* 恒回 0 之外还要真检查：claim 失败说明这个探针已经证明不了别的事了，
           早点让设施把本产品标 disabled，比带着半张表继续跑更清楚。 */
        if (rc != TC_ERR_NONE) return rc;
    }
    return TC_ERR_NONE;
}

static void probe_ready(tc_product* me, int ok) {
    probe_log("probe ready ok=%d preorder=%d parse_state=%d rotl=%d max=%d\n", ok,
              (int)tc_point_state_of(me, "sim.preorder"),
              (int)tc_point_state_of(me, "sim.parse_state"),
              (int)tc_point_state_of(me, "sim.rotl"), (int)tc_point_state_of(me, "sim.max"));
}

/* 每帧写一行会刷爆磁盘，所以只在第 1 次和第 600 次（约 10 秒）各记一行：既证明 tick 在跑，
   又能在 log 上看出一条时间线。 */
static void probe_tick(tc_product* me, uint64_t now_ms) {
    static uint64_t seen;
    (void)me;
    seen += 1;
    if (seen == 1 || seen == 600) {
        probe_log("tick #%llu now=%llu\n", (unsigned long long)seen, (unsigned long long)now_ms);
    }
}

static const tc_product_desc probe = {
    .name = "probe",
    .needs = TC_NEED_CAPTURE | TC_NEED_FRAME | TC_NEED_IPC,
    .start = probe_start,
    .ready = probe_ready,
    .tick = probe_tick,
};

/* 展开 DllMain、tc_products 与锚点引用。产品自己不能再写 DllMain。 */
TC_PRODUCTS(&probe)
