/* 主线程 pump 与后台 worker：两条独立队列，前者在游戏主线程跑（替游戏调函数），后者串行跑慢活
   （写文件）。设施不认识任何业务调用，队列里只有「要执行的函数」。
   主线程 id 与在途计数不在这个文件 —— 它们要跨模块被读（调用层读 id，attach 与生命周期读在途），
   放在队列实现里会让两个模块为一个共享量而依赖队列。它们在 `core_runtime.h`。 */
#ifndef AGENT_PUMP_H
#define AGENT_PUMP_H

#include <stddef.h>
#include <stdint.h>

typedef void (*agent_pump_task)(void* arg);

/** @brief 建两条队列并起 worker 线程。
 *  @return 0 = 可用；1 = worker 线程起不来（此时 pump 仍可用，`tc_post` 恒回 `TC_ERR_QUEUE_FULL`）。 */
int agent_pump_init(void);

void agent_pump_shutdown(void);

/** @brief 跑一轮 pump 队列。只在游戏主线程的帧点 handler 里调。 */
void agent_pump_tick(void);

/** @brief 投给主线程（下一帧 pump 执行）。
 *  @return 0 = 已入队；`TC_ERR_QUEUE_FULL` = 队列满，`fn`/`arg` 都没动。 */
int agent_pump_post(agent_pump_task fn, void* arg);

/** @brief 投给 worker（串行执行）。
 *  @return 0 = 已入队（此后保证 `fn` 跑且只跑一次）；非 0 = 队列满，`fn`/`arg` 都没动。 */
int agent_worker_post(agent_pump_task fn, void* arg);

uint64_t agent_pump_ticks(void);
size_t   agent_pump_queued(void);
size_t   agent_worker_queued(void);

/** @brief 一次调用已经卡了多久（毫秒）。
 *  @note pump 停摆时 `tc_call_submit` 靠它判超时，而不是只靠墙钟——帧停了墙钟照样走，
 *        分不清「在跑」还是「没人取」。 */
#define AGENT_PUMP_STALL_MS 500

/** @brief 帧停了超过 `AGENT_PUMP_STALL_MS` 吗。 */
int agent_pump_stalled(void);

#endif /* AGENT_PUMP_H */
