/* 主线程调用桥的第一项：`sim_do`。IPC 线程只 post 任务，pump tick 在主线程真正调用。 */
#ifndef AGENT_CALL_H
#define AGENT_CALL_H

#include <stdint.h>

/* 返回值：AGENT_CALL_OK / NO_PUMP / BUSY / TIMEOUT。命令语义由调用方定义：
   sim_do(model, command, target)。当前只有 sim_do 的签名经过静态核对。 */
#define AGENT_CALL_OK 1
#define AGENT_CALL_NO_PUMP 2
#define AGENT_CALL_BUSY 3
#define AGENT_CALL_TIMEOUT 4

int agent_call_sim_do(unsigned char command, long long target);

/* 异步调用：submit 后由 pump 执行；poll 按 id 取 phase；cancel 只对 queued 生效。
   槽不复用，第一版最多 8 个异步调用。 */
int agent_call_submit(unsigned char command, long long cycle, uint32_t id);
int agent_call_poll(uint32_t id, const char** phase, int* rc);
int agent_call_cancel(uint32_t id);

#endif
