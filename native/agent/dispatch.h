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

/* 设施自己持有的点（frame.tick）用这个 owner。产品索引从 0 起，不会撞上。 */
#define TC_OWNER_FACILITY (-1)
#define TC_OWNER_NONE     (-2)  /* 还没绑 */

typedef struct {
    const tc_sig*  sig;
    void*          next;  /* 原函数入口，现实里是 trampoline；NULL = 这个点没装上 */
    tc_capability  cap;
    void (*handler)(tc_call*);
    int            owner; /* 产品索引，或 TC_OWNER_FACILITY */
} tc_point_binding;

/**
 * @brief 登记一个点。
 *
 * @param binding 不能为 NULL，`sig` 也不能为 NULL；`next` 为 NULL 表示这个点没装上。
 * @return 0 = 成功；`TC_ERR_ARG` = binding/sig 为 NULL 或 argc 超上限；
 *         `TC_ERR_PHASE` = 表已冻结（设施已过启动期）。
 * @note 重复登记按最后一次生效，但不碰启用位——重绑一次不该把停用的点悄悄打开。
 */
int tc_dispatch_bind(unsigned point_index, const tc_point_binding* binding);

/**
 * @brief 冻结绑定表。
 *
 * @return 0 = 冻结成功；`TC_ERR_PHASE` = 之前已冻结过。
 * @note 冻结之后 `tc_dispatch_bind` 恒失败。热路径因此只读不可变数据 + 一个启用位。
 */
int tc_dispatch_freeze(void);

/** @brief 表冻结了吗。 */
int tc_dispatch_frozen(void);

/**
 * @brief 设一个点的运行期启用位。
 *
 * @param enabled 只能是 0 和 1。
 * @return 0 = 成功；`TC_ERR_ARG` = 越界或 enabled 不是 0/1。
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

/** @brief 这个点的 owner（产品索引 / `TC_OWNER_FACILITY` / `TC_OWNER_NONE`）。越界回 `TC_OWNER_NONE`。 */
int tc_dispatch_owner(unsigned point_index);

#endif /* AGENT_DISPATCH_H */
