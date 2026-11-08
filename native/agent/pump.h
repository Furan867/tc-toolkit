/* 游戏主线程 pump 的队列：hook 只证明“这一帧到了”，真正的游戏调用由 IPC 线程 post、
   主线程 tick 取出执行。第一版只提供队列与计数，不内置任何业务调用。 */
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

#endif
