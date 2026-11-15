/* 主线程 pump：队列在游戏主线程上推进（替游戏调函数）。后台 worker 是另一条队列、另一条线程，
   在 `worker.hh`。

   主线程 id 与在途计数不在这个文件 —— 它们要跨模块被读（调用层读 id，attach 与生命周期读在途），
   放在队列实现里会让两个模块为一个共享量而依赖队列。它们在 `core_runtime.hh`。 */
#ifndef AGENT_PUMP_H
#define AGENT_PUMP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 两条队列的任务形状：pump 与 worker 收的是同一个函数指针类型，所以只在这里定义一次，
   `worker.hh` 拿它去。 */
typedef void (*agent_pump_task)(void* arg);

/** @brief 记下停摆起点。队列本身是静态数组，没有别的初始状态要建。
 *  @note 不记这个起点，「游戏停在菜单、泵从未被调用」会显示成「没停摆」。 */
void agent_pump_init(void);

/** @brief 跑一轮 pump 队列。只在游戏主线程的帧点 handler 里调。 */
void agent_pump_tick(void);

/** @brief 投给主线程（下一帧 pump 执行）。
 *  @return 0 = 已入队；`TC_ERR_QUEUE_FULL` = 队列满，`fn`/`arg` 都没动。 */
int agent_pump_post(agent_pump_task fn, void* arg);

uint64_t agent_pump_ticks(void);
size_t   agent_pump_queued(void);

/** @brief 一次调用已经卡了多久（毫秒）。
 *  @note pump 停摆时 `tc_call_submit` 靠它判超时，而不是只靠墙钟——帧停了墙钟照样走，
 *        分不清「在跑」还是「没人取」。 */
#define AGENT_PUMP_STALL_MS 500

/** @brief 帧停了超过 `AGENT_PUMP_STALL_MS` 吗。 */
int agent_pump_stalled(void);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_PUMP_H */
