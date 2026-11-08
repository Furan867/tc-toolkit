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

/* 在途闸门（spec §6.3）：`preorder` 的 hook 回调进入前置位、返回时清；pump tick 见到
   闸门开着就**不消费**队列（只保持队列，不动它）。用计数而不是布尔：嵌套在途时
   仍然算「在途」，最后一个离开才真正开门。 */
void agent_pump_gate_enter(void);
void agent_pump_gate_leave(void);

/* 停摆判据的毫秒数（spec §6.3）：pump.c 拿它判定，call.c 拿它做分片等待。
   两处各写一个 500 迟早会对不上。 */
#define AGENT_PUMP_STALL_MS 500

/* 停摆。status 与调用路径都该问这一个函数 —— 两处各自掉表算阈值，迟早会给出两种答案。 */
int agent_pump_stalled(void);

#endif
