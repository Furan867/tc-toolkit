/* 后台 worker：一条串行队列 + 一条与主线程无关的线程，跑慢活（写文件）。
   设施不认识任何业务调用，队列里只有「要执行的函数」。

   与主线程 pump 的关系只有任务函数指针类型：`agent_pump_task` 定义在 `pump.hh`，这里拿它来用。 */
#ifndef AGENT_WORKER_H
#define AGENT_WORKER_H

#include "invoke/pump.hh" /* agent_pump_task */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 起 worker 线程。
 *  @return 0 = 可用；1 = 线程起不来（此时 `agent_worker_post` 恒回 `TC_ERR_QUEUE_FULL`）。
 *  @note 必须在产品的 `start` 之前调：`start` 里就允许 `tc_post`，而 `tc_post` 走这条队列。 */
int agent_worker_init(void);

/** @brief 停线程。先把 stop 位置起来再唤醒，已受理的任务仍会跑完。 */
void agent_worker_shutdown(void);

/** @brief 投给 worker（串行执行）。
 *  @return 0 = 已入队（此后保证 `fn` 跑且只跑一次）；非 0 = 队列满，`fn`/`arg` 都没动。 */
int agent_worker_post(agent_pump_task fn, void* arg);

size_t agent_worker_queued(void);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_WORKER_H */
