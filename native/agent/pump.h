/* 游戏主线程 pump 的队列：hook 只证明「这一帧到了」，真正的游戏调用由 IPC 线程 post、主线程 tick
   取出执行。这里不内置任何业务调用。 */
#ifndef AGENT_PUMP_H
#define AGENT_PUMP_H

#include <stddef.h>
#include <stdint.h>

typedef void (*agent_pump_task)(void* arg);

int agent_pump_init(void);
void agent_pump_tick(void);
int agent_pump_post(agent_pump_task fn, void* arg);
uint64_t agent_pump_ticks(void);
size_t agent_pump_queued(void);

/** @brief 进出在途闸门。
 *  @note enter / leave 必须配对：计的是数，最后一个 leave 才真正开门。
 *  @note 门开着时 pump tick 不取队列，任务原样留到下一帧，不丢。spec §6.3。 */
void agent_pump_gate_enter(void);
void agent_pump_gate_leave(void);

/* 停摆判据的毫秒数（spec §6.3）：pump.c 拿它判定，call.c 拿它做分片等待——两处各写一个 500
   迟早会对不上。 */
#define AGENT_PUMP_STALL_MS 500

/** @brief 停摆了吗。
 *  @note status 与调用路径都问这一个函数，别自己算阈值。 */
int agent_pump_stalled(void);

#endif
