/* dispatch 的实现，按一次调用的顺序读：绑定 → tc_dispatch → handler → tc_call_next → 回写。
 *
 * 设计取舍（为什么 tc_call_next 靠"重新装一遍参数再调原函数入口"、以及为什么不用内联汇编）
 * 见 dispatch.h 头部注释。
 */

#include "dispatch.h"

#include "capture.h" /* 前后两条记录是 replace 没改坏行为的证据，见 capture.h 头部 */

#include <windows.h> /* InterlockedIncrement64：同一张表被多个游戏线程同时进 */

#include <stddef.h>
#include <string.h> /* strcmp：call 能力按别名找点，与 facility 的 point_index 同一口径 */

/* 最小表。真正的设施按 k_points_count 开表；这里够探针和单点试验用，满了就在 bind 上报错。 */
#define TC_DISPATCH_MAX_POINTS 64

/* facility.h 只给不透明类型；布局随 ABI 变，产品碰不到它。 */
struct tc_call {
    unsigned        point;
    const tc_sig*   sig;
    const uint64_t* args;
    uint64_t*       args_owned; /* tc_call_new 分配的那块实参缓冲；handler 侧的视图是 NULL */
    void*           next;
    uint64_t        ret;
    int             next_done; /* 原函数执行过：第二次 tc_call_next 不重复执行 */
    int             ret_set;   /* handler 给过返回值：observe 不再补原函数结果 */
};

static tc_point_binding g_points[TC_DISPATCH_MAX_POINTS];
static unsigned         g_points_bound; /* 高水位；小于它的下标可能是空槽 */

/* 运行期启用位，下标就是 g_points 的那一套 point_index（thunk 里那个 per-point 常量），所以它
 * 与 g_points 天然对齐：两边都由「点表下标」寻址，不各自维护一张别名表。
 *
 * 存「停用」而不是「启用」，是因为静态零初始化正好等于 spec §5 要的默认全开；反过来要写
 * `= { [0 ... 63] = 1 }`，那是 GCC 扩展，标准 C11 里没有。
 *
 * 翻这一位不动入口字节：detour 还在，tc_dispatch 照样被调到，只是不再进 handler——装/停 detour
 * 要求目标线程全部暂停，运行期没有这个条件（spec §5/§6）。所以别指望它能省掉「被拦一次」的
 * 成本，它省的是 handler 那份。 */
static unsigned char g_disabled[TC_DISPATCH_MAX_POINTS];

/* 每点的 handler 命中数。只有 control flow 真的进到 handler 那一刻才加一：bypass 的不算、
 * 没绑定 handler 的不算、g_hits 是计数不是「进来过」的标记。拿它除以自己的采样窗才能说
 * 「这个点热」，所以被拦一次却没干活的那些不能算进来。
 *
 * 用互锁自增而不是 `++`：同一个 detour 会被多个游戏线程同时进（见 tc_dispatch 的 b->handler
 * 调用点），非原子的读改写会把计数吃掉。interlocked 的 `volatile LONG64*` 是这个 API 的签名
 * 要求，不是我们要 volatile 语义。 */
static volatile LONG64 g_hits[TC_DISPATCH_MAX_POINTS];

uint64_t tc_dispatch_hits(unsigned point_index)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return 0;
    return (uint64_t)g_hits[point_index];
}

int tc_dispatch_set_enabled(unsigned point_index, int enabled)
{
    if (point_index >= TC_DISPATCH_MAX_POINTS) return 1; /* 越界：位存不下，报错而不是静默丢 */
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

    /* 启用位不在这里碰：它归调用方（facility 按自己的状态表设），重绑一次不该把停用的点
     * 悄悄打开。新点默认全开，靠的就是 g_disabled 的零初始化。 */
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

/* 每个 argc 一个调用点：形参表与真实签名逐个数相同（换类型去调是 UB），所以不写"永远传 16 个
 * 参数让多余的自己忽略"——那条路省 40 行，但标准里没定义。宏只是为了让 16 组形参/实参表
 * 不必手抄两遍。 */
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
    c->next_done = 1; /* 明确放弃原实现：之后不再补调 */
}

void tc_call_next(tc_call* c)
{
    if (c == NULL || c->next_done) return;
    c->next_done = 1;
    if (c->next == NULL) return; /* 没有原入口：ret 保持不动，由 dispatch 按 cap 决定 */

    /* argc 先落地再调：原函数是任意代码，别让编译器在调用之后再去读 c 里的字段。 */
    const uint64_t* args = c->args;
    unsigned argc = c->sig->argc;
    uint64_t ret = invoke_original(c->next, args, argc);
    c->ret = ret;
    c->ret_set = 1;
}

/* ---------------------------------------------------------------- call 能力
 *
 * 外部发起一次调用：自己造 tc_call、填实参、调原函数。与 handler 侧共用 struct tc_call 和
 * invoke_original，但不走 tc_dispatch —— 走它等于让一次「外部发起」再进一次 handler，
 * 而 call 模式本来就没有 handler（TC_CALL 分支只会 tc_call_next），那是绕回自己的递归。
 *
 * 别名解析在这里做一份（facility.c 的 point_index 是同一条规则）：dispatch 已经认识 k_points
 * （tc_dispatch 要拿 tc_point 喂 capture），多一个别名表反而是第二处拼写。 */
static int alias_point_index(const char* alias)
{
    if (alias == NULL || alias[0] == '\0') return -1;
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return (int)i;
    }
    return -1;
}

/* 实参缓冲跟在结构体后面一次分配：free 只有一次，也没有「结构体成功、缓冲失败」的中间态。
 * argc 为 0 时不留尾块，args 就是 NULL —— tc_arg_* 与 invoke_original 的 case 0 都不读它。 */
tc_call* tc_call_new(const char* alias)
{
    int index = alias_point_index(alias);
    if (index < 0) return NULL; /* 点表里没这个别名：不造一个「调用时才发现不行」的句柄 */
    const tc_sig* sig = k_points[index].sig;
    if (sig == NULL || sig->argc > TC_MAX_ARGS) return NULL;

    size_t need = sizeof(tc_call) + (size_t)sig->argc * sizeof(uint64_t);
    /* HEAP_ZERO_MEMORY：实参默认全 0 是契约的一部分（调用方只填它关心的那几个）。 */
    tc_call* c = (tc_call*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, need);
    if (c == NULL) return NULL;
    c->point = (unsigned)index;
    c->sig = sig;
    c->args_owned = sig->argc > 0 ? (uint64_t*)(c + 1) : NULL;
    c->args = c->args_owned;
    return c;
}

/* 越界静默忽略：facility.h 这两个函数没有返回值，报错也递不出去。真正写不进去的原因只有
 * 「i 超出签名 argc」，而那是调用方自己按签名填错了，不是设施该改语义的地方。
 *
 * 只写 args_owned：handler 侧的 tc_call 里 args 指向 thunk 的 param_block（const），
 * 从外面改它等于在 handler 跑的同时改游戏的实参，那不是这个接口承诺的事。 */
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

/* 返回值：0 = 调过了，c->ret 有效；1 = c 为 NULL；2 = 这个点没有原入口（没登记、模块没加载、
 * 或序言不符没装上）。c 记着的 sig 与绑定的 sig 是同一条 k_points 项，argc 用绑定那份。 */
int tc_call_invoke(tc_call* c)
{
    if (c == NULL) return 1;
    const tc_point_binding* b = point_binding(c->point);
    if (b == NULL || b->next == NULL) return 2;

    /* argc 先落地再调：原函数是任意代码，别让编译器在调用之后再去读 c 里的字段。 */
    const uint64_t* args = c->args;
    unsigned argc = b->sig->argc;
    uint64_t ret = invoke_original(b->next, args, argc);
    /* void 点回 0（与 tc_dispatch 的同一口径）：thunk 靠这个跳过写返回寄存器，
     * 外部调用方也不该看到 void 函数 rax 里的垃圾。 */
    c->ret = b->sig->ret == 0 ? 0u : ret;
    c->ret_set = 1;
    c->next_done = 1; /* 已经执行过一次；再 tc_call_next 不该重复执行 */
    return 0;
}

/* 「没 invoke 过」与「原函数返回了 0」在结构体里由 ret_set 区分；对外都回 0 —— 接口没有
 * 「没调过」这个码，而调用方本来也不该在 invoke 之前问。 */
uint64_t tc_call_ret(const tc_call* c)
{
    if (c == NULL || !c->ret_set) return 0;
    return c->ret;
}

/* 实参缓冲与结构体是同一块（见 tc_call_new），一次释放。 */
void tc_call_free(tc_call* c)
{
    if (c == NULL) return;
    HeapFree(GetProcessHeap(), 0, c);
}

uint64_t tc_dispatch(unsigned point_index, const uint64_t* param_block)
{
    const tc_point_binding* b = point_binding(point_index);
    if (b == NULL) return 0; /* 没登记的点：装上来的 thunk 本不该被调到，0 = 不写返回值 */

    /* capture 要 tc_point 是为了 copy_bytes（拷多少参数）与 ret 宽度；下标越界就交 NULL，
     * capture 只记表头，省一条记录比读越界点表强。capture 没初始化时这两次调用是空操作。 */
    const tc_point* point = point_index < k_points_count ? &k_points[point_index] : NULL;
    /* 帧点是设施内部拨帧用的，不是观察对象：每帧记一条，一秒就把环刷满、把真记录挤掉。 */
    const int record = point == NULL || point->kind != TC_POINT_FRAME;
    if (record) agent_capture_note_enter(point_index, point, param_block);

    /* 停用的点：handler 不进来，cap 退化成透传 —— observe 本来就要跑原实现，replace 在这里
     * 也得跑，否则「关掉一个点」会变成「把所有调用吞掉」并返回 0。
     * call 点不看这一位：它压根没装 detour，跳过 handler 只会让外部发起的那次调用悄悄换个
     * 语义（见下面 TC_CALL 分支）。 */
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
        /* observe = 记录后照常执行：handler 没动过返回值就补上原函数的结果 */
        if (!c.next_done && !c.ret_set) tc_call_next(&c);
        break;
    case TC_REPLACE:
        if (!bypass && b->handler != NULL) {
            InterlockedIncrement64(&g_hits[point_index]);
            b->handler(&c);
        }
        if (bypass) tc_call_next(&c); /* 没 handler 就没人给返回值，只能由原实现顶上 */
        break;
    case TC_CALL:
    default:
        /* call 模式的点不装 detour（由外部经 tc_call_invoke 走同一个 thunk）。真从游戏侧进来了
         * 说明装错了，按"没 hook"处理：照常执行原函数，别把调用吞掉。 */
        tc_call_next(&c);
        break;
    }

    /* 用 c.ret 而不是返回值：void 点的返回值在下面被压成 0，那不是 handler 给的数。
     * handler 里崩了就没有这一条 —— 有 entry 没 exit 正好指出是哪个点炸的。 */
    if (record) agent_capture_note_exit(point_index, point, c.ret);

    /* void 点必须回 0：thunk 靠它跳过写返回寄存器（thunk_abi.h 合同 3）。返回值不截断，
     * 按 ret 宽度写 eax 还是 rax 是 thunk 的事。 */
    if (b->sig->ret == 0) return 0;
    return c.ret;
}
