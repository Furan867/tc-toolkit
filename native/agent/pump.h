/* 主线程 pump 与后台 worker：两条独立队列，前者在游戏主线程跑（替游戏调函数），后者串行跑慢活
   （写文件）。设施不认识任何业务调用，队列里只有「要执行的函数」。
   在途计数也放这里：它是「谁还在碰这个产品」的唯一事实来源，dispatch 与 pump 都要问它。 */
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

/* 游戏主线程的线程 id；0 = 还没取到（启动第 1 步之后才有）。call.c 靠它决定同步执行还是投队列。 */
unsigned long agent_pump_main_tid(void);
void          agent_pump_set_main_tid(unsigned long tid);

uint64_t agent_pump_ticks(void);
size_t   agent_pump_queued(void);
size_t   agent_worker_queued(void);

/** @brief 在途计数 +1 / -1。每产品一个。
 *  @note 成对使用，`tc_product_busy_enter` 之后必须走到 `leave`——`stop` 延迟就靠这个数归零。 */
void tc_product_busy_enter(unsigned product_index);
void tc_product_busy_leave(unsigned product_index);

/** @brief 这个产品当前还有几个在途。 */
unsigned tc_product_busy(unsigned product_index);

/** @brief 一次调用已经卡了多久（毫秒）。
 *  @note pump 停摆时 `tc_call_submit` 靠它判超时，而不是只靠墙钟——帧停了墙钟照样走，
 *        分不清「在跑」还是「没人取」。 */
#define AGENT_PUMP_STALL_MS 500

/** @brief 帧停了超过 `AGENT_PUMP_STALL_MS` 吗。 */
int agent_pump_stalled(void);

#endif /* AGENT_PUMP_H */
