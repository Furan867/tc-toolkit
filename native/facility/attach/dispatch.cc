/* 绑定表与三种能力的通路：thunk 进来 → 记 entry → handler → 原实现 → 记 exit；另有一条不经 detour
   的路（tc_dispatch_invoke，由 `tc_call_submit` 发起）只调原实现。
   表在启动期写完就冻结（spec §7 第 8 步），热路径上只读不可变数据 + 一个启用位，所以这里没有锁。 */
#include "attach/dispatch.hh"

#include "capture/capture.hh"
#include "core/core_product.hh" /* tc_core_product_at：owner 索引 → 产品令牌 */
#include "core/core_runtime.hh" /* 在途计数：产品的 stop 延迟到它归零 */

#include <windows.h>

#include <stddef.h>

#define TC_DISPATCH_MAX_POINTS 64

/* 一次调用。handler 返回后它就失效（在 tc_dispatch 的栈上），别存到 handler 之外。 */
struct tc_call {
    const char*     alias;       /* 指向点表，进程生命期内有效 */
    const tc_sig*   sig;
    const uint64_t* param_block; /* thunk 搬过来的实参：寄存器到这儿已经还原不回去了 */
    void*           next;        /* 原实现入口（现实里是 trampoline），NULL = 这个点没装上 */
    unsigned        point;
    int             owner;       /* 产品索引 / TC_OWNER_FACILITY / TC_OWNER_NONE */
    uint64_t        ret;
    int             next_called; /* handler 走过 tc_call_next / tc_return_void 吗 */
};

static tc_point_binding g_points[TC_DISPATCH_MAX_POINTS];
static unsigned         g_points_bound;

/* 存「停用」而不是「启用」：静态零初始化正好等于默认全开，反过来只能靠 GCC 的 [0 ... 63] 扩展 */
static unsigned char g_disabled[TC_DISPATCH_MAX_POINTS];

/* 只数真进到 handler 的那一次：bypass 与没绑 handler 的调用不算，否则「被拦过」会当成「热」 */
static volatile LONG64 g_hits[TC_DISPATCH_MAX_POINTS];

/* 启动期单线程写完即冻结，之后只读：用 int 而不是原子量，热路径因此不用付一次锁前缀 */
static int g_frozen;

uint64_t tc_dispatch_hits(unsigned point_index)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return 0;
    return (uint64_t)g_hits[point_index];
}

int tc_dispatch_set_enabled(unsigned point_index, int enabled)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return TC_ERR_ARG;
    if (enabled != 0 && enabled != 1) return TC_ERR_ARG;
    g_disabled[point_index] = enabled ? 0u : 1u;
    return 0;
}

int tc_dispatch_set_product_enabled(int product, int enabled)
{
    if (enabled != 0 && enabled != 1) return TC_ERR_ARG;
    if (product < 0) return TC_ERR_ARG;
    /* 遍历本表自己的 owner 字段：产品级开关的语义是「这个产品认领的点不调 handler」，
       只与绑定关系有关。去读 core 的产品表不增加任何信息，只会造一条 core ← core 以外的反向边。 */
    for (unsigned i = 0; i < g_points_bound; ++i) {
        if (g_points[i].sig == NULL) continue;
        if (g_points[i].owner != product) continue;
        g_disabled[i] = enabled ? 0u : 1u;
    }
    return 0;
}

int tc_dispatch_freeze(void)
{
    if (g_frozen) return TC_ERR_PHASE;
    g_frozen = 1;
    return 0;
}

int tc_dispatch_frozen(void)
{
    return g_frozen;
}

int tc_dispatch_bind(unsigned point_index, const tc_point_binding* binding)
{
    if (g_frozen) return TC_ERR_PHASE;
    if (binding == NULL || binding->sig == NULL) return TC_ERR_ARG;
    if (binding->sig->argc > TC_MAX_ARGS) return TC_ERR_ARG;
    /* tc_sig 是生成物，ret 只可能是三档；这里还拦得住「改了 signatures.py 没重跑生成器」 */
    if (binding->sig->ret != TC_VOID && binding->sig->ret != TC_INT && binding->sig->ret != TC_PTR)
        return TC_ERR_ARG;
    if (binding->cap != TC_OBSERVE && binding->cap != TC_REPLACE && binding->cap != TC_CALL)
        return TC_ERR_ARG;
    if (point_index >= TC_DISPATCH_MAX_POINTS) return TC_ERR_ARG;
    if (binding->cap != TC_CALL && binding->handler == NULL) return TC_ERR_ARG;

    g_points[point_index] = *binding;
    if (g_points_bound <= point_index) g_points_bound = point_index + 1;
    return 0;
}

int tc_dispatch_owner(unsigned point_index)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return TC_OWNER_NONE;
    if (g_points[point_index].sig == NULL) return TC_OWNER_NONE;
    return g_points[point_index].owner;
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
    return (long long)c->param_block[i];
}

void* tc_arg_ptr(const tc_call* c, int i)
{
    if (c == NULL || i < 0 || (unsigned)i >= c->sig->argc) return NULL;
    return (void*)(uintptr_t)c->param_block[i];
}

void tc_set_ret_int(tc_call* c, long long v)
{
    if (c == NULL) return;
    c->ret = (uint64_t)v;
}

void tc_return_void(tc_call* c)
{
    if (c == NULL) return;
    c->ret = 0;
    c->next_called = 1;
}

void tc_call_next(tc_call* c)
{
    if (c == NULL || c->next_called) return;
    c->next_called = 1;
    if (c->next == NULL) return;
    c->ret = invoke_original(c->next, c->param_block, c->sig->argc);
    /* void 点不拿 RAX 里的残留冒充返回值 */
    if (c->sig->ret == TC_VOID) c->ret = 0;
}

uint64_t tc_call_result(const tc_call* c)
{
    if (c == NULL) return 0;
    return c->ret;
}

tc_product* tc_call_product(const tc_call* c)
{
    /* 设施自留点与自己伪造的 owner 都不是产品，没有令牌可给 */
    if (c == NULL || c->owner < 0) return NULL;
    return tc_core_product_at((unsigned)c->owner);
}

const char* tc_call_alias(const tc_call* c)
{
    if (c == NULL) return NULL;
    return c->alias;
}

int tc_dispatch_invoke(unsigned point_index, const uint64_t* args, unsigned nargs, uint64_t* ret)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return TC_ERR_ARG;
    const tc_point_binding* b = point_binding(point_index);
    if (b == NULL || b->next == NULL) return TC_ERR_NOT_CALLABLE;
    if (nargs > (unsigned)b->sig->argc) return TC_ERR_ARG;
    if (args == NULL && nargs > 0) return TC_ERR_ARG;

    /* 缺的槽按 0 传：调用方只填它知道的那几个，剩下的由签名补零，而不是读栈上的残留 */
    uint64_t slots[TC_MAX_ARGS] = {0};
    for (unsigned i = 0; i < nargs; ++i) slots[i] = args[i];

    const uint64_t value = invoke_original(b->next, slots, (unsigned)b->sig->argc);
    if (ret != NULL) {
        switch (b->sig->ret) {
        case TC_PTR: *ret = value; break;
        case TC_INT:
            /* 按签名宽度掩，不能一律当 32 位：i64 返回值掩到 32 位会把 -1 读成 0xFFFFFFFF。
               宽的就是原值，窄的高位才是寄存器残留。 */
            if (b->sig->ret_width >= 8) {
                *ret = value;
            } else {
                *ret = value & ((UINT64_C(1) << (b->sig->ret_width * 8)) - 1);
            }
            break;
        default:     *ret = 0; break;
        }
    }
    return TC_ERR_NONE;
}

/* 在途计数只认产品：设施自留点（TC_OWNER_FACILITY）与没绑的点扣不到「哪个产品还在跑」上 */
static int owner_is_product(int owner)
{
    return owner >= 0;
}

static void call_handler(const tc_point_binding* b, tc_call* c)
{
    InterlockedIncrement64(&g_hits[c->point]);
    /* 成对且同判据：中途不留半次计数，否则产品的 stop 永远等不到归零 */
    const int counted = owner_is_product(b->owner);
    if (counted) tc_product_busy_enter((unsigned)b->owner);
    b->handler(c);
    if (counted) tc_product_busy_leave((unsigned)b->owner);
}

uint64_t tc_dispatch(unsigned point_index, const uint64_t* param_block)
{
    const tc_point_binding* b = point_binding(point_index);
    if (b == NULL) return 0;

    const tc_point* point = point_index < k_points_count ? &k_points[point_index] : NULL;
    /* 帧点是设施内部拨帧用的，不是观察对象：每帧记一条，一秒就把环刷满、把真记录挤掉。 */
    const int record = point == NULL || point->kind != TC_POINT_FRAME;
    if (record) agent_capture_note_enter(b->owner, point_index, point, param_block);

    /* 停用只跳过 handler：入口字节仍是 jmp，原实现照跑；call 点不看这一位（它没装 detour） */
    const int bypass = g_disabled[point_index] != 0;

    tc_call c;
    c.alias = point != NULL ? point->alias : NULL;
    c.sig = b->sig;
    c.param_block = param_block;
    c.next = b->next;
    c.point = point_index;
    c.owner = b->owner;
    c.ret = 0;
    c.next_called = 0;

    switch (b->cap) {
    case TC_OBSERVE:
        if (!bypass && b->handler != NULL) call_handler(b, &c);
        /* observe 下 tc_call_next 是可选的：handler 什么都不做也要放行原实现 */
        if (!c.next_called) tc_call_next(&c);
        break;
    case TC_REPLACE:
        if (bypass || b->handler == NULL) {
            /* 停用与没 handler 都退回原实现，与「从来没被接管过」一致 */
            tc_call_next(&c);
        } else {
            /* 不补调：返回值只来自 handler（没调 next 就是 tc_set_ret_int 设的那个） */
            call_handler(b, &c);
        }
        break;
    case TC_CALL:
    default:
        tc_call_next(&c);
        break;
    }

    if (record) agent_capture_note_exit(b->owner, point_index, point, c.ret);

    if (b->sig->ret == TC_VOID) return 0;
    return c.ret;
}
