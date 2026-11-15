/* 按别名向点表里的任意点发起一次调用。
   原函数碰的是关卡/仿真状态，那些状态只在主线程被读改写（见 dispatch.hh），所以发起方
   （IPC 线程、worker）只能把任务投给 pump；主线程自己调就直接同步跑，不绕队列。 */
#ifndef AGENT_CALL_H
#define AGENT_CALL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 发起一次调用并等结果。
 *
 * @param owner      发起方（产品索引，或 `TC_OWNER_FACILITY`）；共用一条单飞槽。
 * @param args       按别名签名逐槽填，nargs <= 签名的 argc，少的槽按 0 传。
 * @param ret        可为 NULL；非 NULL 时写回返回值（void 点恒 0）。
 * @param timeout_ms 整个等待的总预算，0 = 默认 10 s。
 * @return `TC_ERR_*` 的一档：`TC_ERR_NONE` 成功；`TC_ERR_UNKNOWN_ALIAS` 没这个别名；
 *         `TC_ERR_ARG` nargs 超签名；`TC_ERR_NOT_CALLABLE` 没有原入口；
 *         `TC_ERR_PHASE` 调用者是主线程但主线程 id 未知（不自等）,或 pump 没装；
 *         `TC_ERR_BUSY` 已有一次在途；`TC_ERR_TIMEOUT` 超时或帧停摆。
 * @note 一次只允许一个在途调用，第二次立刻回 BUSY，不排队。超时/停摆之后那条任务可能还在
 *       队列里、之后某一帧照样执行——拿到非 NONE 就不要再假定游戏状态。
 */
int tc_call_submit(int owner, const char* alias, const uint64_t* args, unsigned nargs,
                   unsigned timeout_ms, uint64_t* ret);

/**
 * @brief 「泵会转吗」：任一帧点 LIVE 即为真。
 *
 * @param is_live 帧点 index → 是否 LIVE 的判据（生产路径传 `tc_core_point_state` 那一档）。
 * @return 1 = 至少一个帧点 LIVE；0 = 一个都没有（含一个帧点都没装）。
 * @note 传入判据而不是直接读点状态：离线判据要能造出「两个帧点一个 LIVE 一个 FAILED」而不用真起设施。
 */
int tc_call_frame_ready(int (*is_live)(unsigned index));

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_CALL_H */
