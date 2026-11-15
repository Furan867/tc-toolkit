/* 一个点的绑定位，与一次调用从 thunk 走到 handler 再走回原函数的通路；不认识游戏、点表校验、
   detour 安装（在 lifecycle.cc）。
   tc_call_next 只能「重装参数、再调原函数入口」：thunk 已把实参搬进 param_block，到 dispatch
   手里时 rcx/rdx/r8/r9 早不是原始值。
   已知边界：只有整数/指针参数（浮点走 xmm0-3 不还原）；变参不支持。 */
#ifndef AGENT_DISPATCH_H
#define AGENT_DISPATCH_H

#include <stdint.h>

#include "core/core_point.hh" /* TC_OWNER_FACILITY / TC_OWNER_NONE：owner 的取值只有一处定义 */
#include "facility.h"
#include "attach/points.h"    /* tc_sig：签名只有一种形状，别在这里复制一份 */
#include "attach/thunk_abi.h" /* tc_dispatch 的声明 */

#ifdef __cplusplus
extern "C" {
#endif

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
 * @brief 按 owner 翻一批点的启用位（产品级 enable/disable 用）。
 *
 * @param product 产品索引；负数（设施自留点）不是可翻的对象，直接回 `TC_ERR_ARG`。
 * @return 0 = 成功（含「这个产品一个点都没绑」）；`TC_ERR_ARG` = enabled 不是 0/1 或 product 越界。
 * @note 遍历的是本表自己的 `owner` 字段，不读 core 的产品表 —— 产品级开关的语义是「这个产品认领的
 *       点不调 handler」，只与绑定关系有关。反向依赖（attach 读 core 产品表）会造出
 *       `core ↔ attach` 的环，而这里并不需要那个信息。
 */
int tc_dispatch_set_product_enabled(int product, int enabled);

/**
 * @brief 这个点的 handler 真被执行过多少次。
 *
 * @return 越界（>= TC_DISPATCH_MAX_POINTS）回 0。bypass 的、没绑 handler 的、从游戏侧进到 call
 *         分支的都不算。
 */
uint64_t tc_dispatch_hits(unsigned point_index);

/** @brief 这个点的 owner（产品索引 / `TC_OWNER_FACILITY` / `TC_OWNER_NONE`）。越界回 `TC_OWNER_NONE`。 */
int tc_dispatch_owner(unsigned point_index);

/**
 * @brief 直接执行某个点的原入口，把实参搬进去、返回值读回来。
 *
 * @param args  按签名逐槽填；nargs 可以比签名少（少的槽补 0），多了算 `TC_ERR_ARG`。
 * @param ret   可为 NULL。
 * @return 0 = 成功；`TC_ERR_ARG` = 越界或 nargs 超签名；`TC_ERR_NOT_CALLABLE` = 没有原入口
 *         （模块没加载 / 序言不符 / 没绑上）。
 * @note 不写 capture：call 点没有 detour，也没有 entry/exit 语义可记。
 * @warning 只能在游戏主线程调 —— 原函数碰的是关卡/仿真状态。
 */
int tc_dispatch_invoke(unsigned point_index, const uint64_t* args, unsigned nargs, uint64_t* ret);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_DISPATCH_H */
