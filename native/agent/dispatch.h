/* 本文件管一个点的绑定位，与一次调用从 thunk 走到 handler 再走回原函数的通路；不认识游戏、
 * 点表校验、detour 安装（在 facility.c）。tc_dispatch_bind 是 tc_attach 的最小替身，返回值同口径
 * （3 = 已装，2 = 无 handler，1 = 点不存在，0 或负 = 参数错），好让 tc_attach 之后直接转调它。
 *
 * tc_call_next 只能「重装参数、再调原函数入口」：thunk 已把实参搬进 param_block，到 dispatch
 * 手里时 rcx/rdx/r8/r9 早不是原始值，想留现场只能改 thunk 生成物，而那份合同是冻结的；按 Win64
 * 重装之后原函数看到的东西，与它被游戏直接调时相同。
 *
 * 「装寄存器」不写内联汇编：本文件要同时经默认 AT&T 与 -masm=intel 编译，
 * .intel_syntax/.att_syntax 在两种模式下都救不回来（实测报 operand size mismatch），改用按 argc
 * 选调用点的函数指针类型让编译器自己填（形参个数须与真实签名相同，否则是 UB）。
 *
 * 已知边界（facility.h 的 tc_kind 之外出不来）：只有整数/指针参数，浮点走 xmm0-3 不还原；变参不支持。
 */
#ifndef AGENT_DISPATCH_H
#define AGENT_DISPATCH_H

#include <stdint.h>

#include "facility.h"
#include "points.h"    /* tc_sig：签名只有一种形状，别在这里复制一份 */
#include "thunk_abi.h" /* tc_dispatch 的声明 */

typedef struct {
    const tc_sig*  sig;
    void*          next;  /* 原函数入口，现实里是 trampoline；NULL = 这个点没装上 */
    tc_capability  cap;
    void (*handler)(tc_call*);
} tc_point_binding;

/* 登记一个点；返回值同 tc_attach（见上）。重复登记按最后一次生效，但**不碰启用位**：
 * 启用位归调用方管（见 tc_dispatch_set_enabled），重绑一次不该把停用的点悄悄打开。 */
int tc_dispatch_bind(unsigned point_index, const tc_point_binding* binding);

/* 运行期启用位，按 point_index 寻址，默认全开。停用 = 不调 handler、直接执行原实现；入口字节
 * 不变，detour 照旧进 tc_dispatch。只对 observe/replace 有意义（call 点没有 detour，不认这一位）。
 * 返回 0 成功，1 = point_index 超出表长（没登记就设位也算成功：位不依赖绑定）。 */
int tc_dispatch_set_enabled(unsigned point_index, int enabled);

/* 这个点的 handler 真被执行过多少次（bypass 的、没绑 handler 的、从游戏侧进到 call 分支的
 * 都不算）；越界（>= TC_DISPATCH_MAX_POINTS）回 0。
 * 设施状态表靠它吐 hits，所以它是读接口：计数只在 tc_dispatch 里加。 */
uint64_t tc_dispatch_hits(unsigned point_index);

/* call 能力（tc_call_new / tc_call_invoke / tc_call_free，声明在 facility.h）在这里实现。
 *
 * **tc_call_invoke 只能在游戏主线程调。** 它直接进原函数，而原函数是游戏代码：碰的是
 * 关卡/仿真状态，那些状态只在主线程被读改写（坑表里「触发链只能在主线程执行」同一条）。
 * 本文件不做线程校验也不做转发——post 是调用方的事：主线程之外的调用方（ipc.c 这种）必须
 * 先 agent_pump_post 到 pump 上再执行，样板是 call.c 的 agent_call_submit。 */

#endif /* AGENT_DISPATCH_H */
