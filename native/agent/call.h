/* 主线程调用桥的第一项：`sim_do`。IPC 线程只 post 任务，pump tick 在主线程真正调用。 */
#ifndef AGENT_CALL_H
#define AGENT_CALL_H

#include <stdint.h>

/* 成功等任务执行完返回 1；pump 队列满/超时返回 0。命令语义由调用方定义：
   sim_do(model, command, target)。当前只有 sim_do 的签名经过静态核对。 */
int agent_call_sim_do(unsigned char command, long long target);

#endif
