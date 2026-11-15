/* 生命周期层（`lifecycle.cc`）给控制面（`ipc.cc`）与离线判据暴露的入口。
 *
 * 为什么单独一个头：旧的 `facility_internal.h` 把三件不相关的东西混在一处 —— attach 的
 * `tc_dispatch_invoke`、调用层的 `tc_call_frame_ready`、产品与点的整条快照。那个混杂本身就是
 * `dispatch ↔ facility`、`call ↔ facility` 两个环的成因：每个模块都只为拿其中一个声明，就把整份
 * 跨层的面（含对方的实现所在处）拖了进来。
 *
 * 这里只放「实现确实在生命周期层」的入口。快照不在这里 —— 拼快照要 attach 的命中数，归唯一
 * 消费者 `ipc.cc`；查询字段的 getter 在 `core_*.h`。
 */
#ifndef AGENT_LIFECYCLE_INTERNAL_H
#define AGENT_LIFECYCLE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "facility_host.h" /* tc_config：tc_facility_config 的返回类型 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 翻产品级 active 位（对应 `product.enable` / `product.disable`）。
 *
 * @return 0 = 成功；`TC_ERR_ARG` = 没这个产品或 active 不是 0/1；
 *         `TC_ERR_PHASE` = 设施还没到 READY；`TC_ERR_BUSY` = 刚 disable 不久、`stop` 还没跑完。
 * @note 只翻位，不 install、不碰 detour。它顺带把 attach 的启用位同步过去。
 */
int tc_facility_product_set_active(const char* name, int active);

/** @brief 设施走完 14 步了吗（`TC_PHASE_READY` 之后为 1）。 */
int tc_facility_is_ready(void);

/** @brief 启动时拿到的那份 cfg 的拷贝（流程结束后仍有效）。 */
const tc_config* tc_facility_config(void);

/** @brief 点表里几个点（编译期常量，设施起来之前也能报）。 */
unsigned tc_facility_point_count(void);

/**
 * @brief 把一条自定义 verb 请求分发给 claim 了它的产品。
 *
 * @param handled 出参：1 = 有人认领并写了 reply；0 = 没这个 verb。
 * @return 0 = 成功；`TC_ERR_ARG` = 参数不合法；`TC_ERR_QUEUE_FULL` = reply 装不下。
 * @note 回调在 IPC 线程上跑，产品自己保证线程安全。
 */
int tc_facility_verb_dispatch(const char* verb, const char* req, char* reply, size_t cap,
                              int* handled);

/**
 * @brief 推进一帧：check_pending_stops + pump + 产品 tick。
 *
 * @param now_ms 本帧时间戳（`GetTickCount64()`）。
 * @return 1 = 这一帧真推进了；0 = 同一毫秒已推进过，本次没动任何东西。
 * @note 帧点有两个（`frame.pump` 每帧都到、`frame.tick` 只在编辑器里），一次主循环可能两个都
 *       命中。没有这道守卫，同一帧会推进两遍：tick 翻倍，`stop` 的「至少晚一帧」被吃掉。
 */
int tc_facility_frame_advance(uint64_t now_ms);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_LIFECYCLE_INTERNAL_H */
