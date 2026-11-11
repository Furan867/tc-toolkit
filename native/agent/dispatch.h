/* 一个点的绑定位，与一次调用从 thunk 走到 handler 再走回原函数的通路；不认识游戏、点表校验、
   detour 安装（在 facility.c）。
   tc_call_next 只能「重装参数、再调原函数入口」：thunk 已把实参搬进 param_block，到 dispatch
   手里时 rcx/rdx/r8/r9 早不是原始值。
   已知边界：只有整数/指针参数（浮点走 xmm0-3 不还原）；变参不支持。 */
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

/**
 * @brief 登记一个点。
 *
 * @param binding 不能为 NULL，`sig` 也不能为 NULL；`next` 为 NULL 表示这个点没装上。
 * @return tc_attach_result 的一档，口径同 tc_attach。
 * @note tc_attach 与装 detour 都经 facility.c 的 bind_to_dispatch 落到这里。重复登记按最后一次
 *       生效，但不碰启用位——重绑一次不该把停用的点悄悄打开。
 */
int tc_dispatch_bind(unsigned point_index, const tc_point_binding* binding);

/**
 * @brief 设一个点的运行期启用位。
 *
 * @param enabled 只能是 0 和 1。
 * @return 0 = 成功；1 = point_index 超出表长（没登记就设位也算成功：位不依赖绑定）。
 * @note 按 point_index 寻址，默认全开。停用 = 不调 handler、直接执行原实现；入口字节不变，
 *       detour 照旧进 tc_dispatch。只对 observe/replace 有意义（call 点没有 detour，不认这一位）。
 */
int tc_dispatch_set_enabled(unsigned point_index, int enabled);

/**
 * @brief 这个点的 handler 真被执行过多少次。
 *
 * @return 越界（>= TC_DISPATCH_MAX_POINTS）回 0。bypass 的、没绑 handler 的、从游戏侧进到 call
 *         分支的都不算。
 */
uint64_t tc_dispatch_hits(unsigned point_index);

/* call 能力（tc_call_new / tc_call_invoke / tc_call_free，声明在 facility.h）在这里实现。
   **tc_call_invoke 只能在游戏主线程调。** 本文件不做线程校验也不做转发：主线程之外的调用方
   （ipc.c 这种）必须先 agent_pump_post 到 pump 上再执行，样板是 call.c 的 agent_call_submit。 */

#endif /* AGENT_DISPATCH_H */
