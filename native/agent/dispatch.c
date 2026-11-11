#include "dispatch.h"

#include "capture.h"

#include <windows.h>

#include <stddef.h>
#include <string.h>

#define TC_DISPATCH_MAX_POINTS 64

struct tc_call {
    unsigned        point;
    const tc_sig*   sig;
    const uint64_t* args;
    uint64_t*       args_owned;
    void*           next;
    uint64_t        ret;
    int             next_done;
    int             ret_set;
};

static tc_point_binding g_points[TC_DISPATCH_MAX_POINTS];
static unsigned         g_points_bound;

/* 存「停用」而不是「启用」：静态零初始化正好等于默认全开，反过来只能靠 GCC 的 [0 ... 63] 扩展 */
static unsigned char g_disabled[TC_DISPATCH_MAX_POINTS];

/* 只数真进到 handler 的那一次：bypass 与没绑 handler 的调用不算，否则「被拦过」会当成「热」 */
static volatile LONG64 g_hits[TC_DISPATCH_MAX_POINTS];

uint64_t tc_dispatch_hits(unsigned point_index)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return 0;
    return (uint64_t)g_hits[point_index];
}

int tc_dispatch_set_enabled(unsigned point_index, int enabled)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return 1;
    g_disabled[point_index] = enabled ? 0u : 1u;
    return 0;
}

int tc_dispatch_bind(unsigned point_index, const tc_point_binding* binding)
{
    if (binding == NULL || binding->sig == NULL) return 0;
    if (binding->sig->argc > TC_MAX_ARGS) return 0;
    if (binding->sig->ret != 0 && binding->sig->ret != TC_INT && binding->sig->ret != TC_PTR) return 0;
    if (binding->cap != TC_OBSERVE && binding->cap != TC_REPLACE && binding->cap != TC_CALL) return 0;
    if (point_index >= TC_DISPATCH_MAX_POINTS) return 1;
    if (binding->cap != TC_CALL && binding->handler == NULL) return 2;

    g_points[point_index] = *binding;
    if (g_points_bound <= point_index) g_points_bound = point_index + 1;
    return 3;
}

static const tc_point_binding* point_binding(unsigned point_index)
{
    if (point_index >= g_points_bound) return NULL;
    if (g_points[point_index].sig == NULL) return NULL;
    return &g_points[point_index];
}

/* 按 argc 选函数指针类型让编译器填寄存器；形参表必须与真实签名逐个数相同（换类型是 UB），内联汇编在两种语法模式下不可共存 */
#define TC_P4  uint64_t, uint64_t, uint64_t, uint64_t
#define TC_P8  TC_P4, TC_P4
#define TC_P12 TC_P8, TC_P4
#define TC_P16 TC_P8, TC_P8

#define TC_A1  a[0]
#define TC_A2  a[0], a[1]
#define TC_A3  a[0], a[1], a[2]
#define TC_A4  a[0], a[1], a[2], a[3]
#define TC_A5  TC_A4, a[4]
#define TC_A6  TC_A5, a[5]
#define TC_A7  TC_A6, a[6]
#define TC_A8  TC_A4, a[4], a[5], a[6], a[7]
#define TC_A9  TC_A8, a[8]
#define TC_A10 TC_A9, a[9]
#define TC_A11 TC_A10, a[10]
#define TC_A12 TC_A8, a[8], a[9], a[10], a[11]
#define TC_A13 TC_A12, a[12]
#define TC_A14 TC_A13, a[13]
#define TC_A15 TC_A14, a[14]
#define TC_A16 TC_A12, a[12], a[13], a[14], a[15]

static uint64_t invoke_original(void* target, const uint64_t* a, unsigned argc)
{
    switch (argc) {
    case 0:  return ((uint64_t (*)(void))target)();
    case 1:  return ((uint64_t (*)(uint64_t))target)(TC_A1);
    case 2:  return ((uint64_t (*)(uint64_t, uint64_t))target)(TC_A2);
    case 3:  return ((uint64_t (*)(uint64_t, uint64_t, uint64_t))target)(TC_A3);
    case 4:  return ((uint64_t (*)(TC_P4))target)(TC_A4);
    case 5:  return ((uint64_t (*)(TC_P4, uint64_t))target)(TC_A5);
    case 6:  return ((uint64_t (*)(TC_P4, uint64_t, uint64_t))target)(TC_A6);
    case 7:  return ((uint64_t (*)(TC_P4, uint64_t, uint64_t, uint64_t))target)(TC_A7);
    case 8:  return ((uint64_t (*)(TC_P8))target)(TC_A8);
    case 9:  return ((uint64_t (*)(TC_P8, uint64_t))target)(TC_A9);
    case 10: return ((uint64_t (*)(TC_P8, uint64_t, uint64_t))target)(TC_A10);
    case 11: return ((uint64_t (*)(TC_P8, uint64_t, uint64_t, uint64_t))target)(TC_A11);
    case 12: return ((uint64_t (*)(TC_P12))target)(TC_A12);
    case 13: return ((uint64_t (*)(TC_P12, uint64_t))target)(TC_A13);
    case 14: return ((uint64_t (*)(TC_P12, uint64_t, uint64_t))target)(TC_A14);
    case 15: return ((uint64_t (*)(TC_P12, uint64_t, uint64_t, uint64_t))target)(TC_A15);
    case 16: return ((uint64_t (*)(TC_P16))target)(TC_A16);
    default: return 0;
    }
}

long long tc_arg_int(const tc_call* c, int i)
{
    if (c == NULL || i < 0 || (unsigned)i >= c->sig->argc) return 0;
    return (long long)c->args[i];
}

void* tc_arg_ptr(const tc_call* c, int i)
{
    if (c == NULL || i < 0 || (unsigned)i >= c->sig->argc) return NULL;
    return (void*)(uintptr_t)c->args[i];
}

void tc_set_ret_int(tc_call* c, long long v)
{
    if (c == NULL) return;
    c->ret = (uint64_t)v;
    c->ret_set = 1;
}

void tc_return_void(tc_call* c)
{
    if (c == NULL) return;
    c->ret = 0;
    c->ret_set = 1;
    c->next_done = 1;
}

void tc_call_next(tc_call* c)
{
    if (c == NULL || c->next_done) return;
    c->next_done = 1;
    if (c->next == NULL) return;

    const uint64_t* args = c->args;
    unsigned argc = c->sig->argc;
    uint64_t ret = invoke_original(c->next, args, argc);
    c->ret = ret;
    c->ret_set = 1;
}

static int alias_point_index(const char* alias)
{
    if (alias == NULL || alias[0] == '\0') return -1;
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return (int)i;
    }
    return -1;
}

tc_call* tc_call_new(const char* alias)
{
    int index = alias_point_index(alias);
    if (index < 0) return NULL;
    const tc_sig* sig = k_points[index].sig;
    if (sig == NULL || sig->argc > TC_MAX_ARGS) return NULL;

    size_t need = sizeof(tc_call) + (size_t)sig->argc * sizeof(uint64_t);
    tc_call* c = (tc_call*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, need);
    if (c == NULL) return NULL;
    c->point = (unsigned)index;
    c->sig = sig;
    c->args_owned = sig->argc > 0 ? (uint64_t*)(c + 1) : NULL;
    c->args = c->args_owned;
    return c;
}

void tc_call_set_int(tc_call* c, int i, long long v)
{
    if (c == NULL || c->args_owned == NULL) return;
    if (i < 0 || (unsigned)i >= c->sig->argc) return;
    c->args_owned[i] = (uint64_t)v;
}

void tc_call_set_ptr(tc_call* c, int i, void* p)
{
    if (c == NULL || c->args_owned == NULL) return;
    if (i < 0 || (unsigned)i >= c->sig->argc) return;
    c->args_owned[i] = (uint64_t)(uintptr_t)p;
}

int tc_call_invoke(tc_call* c)
{
    if (c == NULL) return 1;
    const tc_point_binding* b = point_binding(c->point);
    if (b == NULL || b->next == NULL) return 2;

    const uint64_t* args = c->args;
    unsigned argc = b->sig->argc;
    uint64_t ret = invoke_original(b->next, args, argc);
    c->ret = b->sig->ret == 0 ? 0u : ret;
    c->ret_set = 1;
    c->next_done = 1;
    return 0;
}

uint64_t tc_call_ret(const tc_call* c)
{
    if (c == NULL || !c->ret_set) return 0;
    return c->ret;
}

void tc_call_free(tc_call* c)
{
    if (c == NULL) return;
    HeapFree(GetProcessHeap(), 0, c);
}

uint64_t tc_dispatch(unsigned point_index, const uint64_t* param_block)
{
    const tc_point_binding* b = point_binding(point_index);
    if (b == NULL) return 0;

    const tc_point* point = point_index < k_points_count ? &k_points[point_index] : NULL;
    /* 帧点是设施内部拨帧用的，不是观察对象：每帧记一条，一秒就把环刷满、把真记录挤掉。 */
    const int record = point == NULL || point->kind != TC_POINT_FRAME;
    if (record) agent_capture_note_enter(point_index, point, param_block);

    /* 停用只跳过 handler：入口字节仍是 jmp，原实现照跑；call 点不看这一位（它没装 detour） */
    const int bypass = g_disabled[point_index] != 0;

    tc_call c;
    c.point = point_index;
    c.sig = b->sig;
    c.args = param_block;
    c.next = b->next;
    c.ret = 0;
    c.next_done = 0;
    c.ret_set = 0;

    switch (b->cap) {
    case TC_OBSERVE:
        if (!bypass && b->handler != NULL) {
            InterlockedIncrement64(&g_hits[point_index]);
            b->handler(&c);
        }
        if (!c.next_done && !c.ret_set) tc_call_next(&c);
        break;
    case TC_REPLACE:
        if (!bypass && b->handler != NULL) {
            InterlockedIncrement64(&g_hits[point_index]);
            b->handler(&c);
        }
        if (bypass) tc_call_next(&c);
        break;
    case TC_CALL:
    default:
        tc_call_next(&c);
        break;
    }

    if (record) agent_capture_note_exit(point_index, point, c.ret);

    if (b->sig->ret == 0) return 0;
    return c.ret;
}
