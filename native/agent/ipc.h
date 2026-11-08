/* 游戏内 DLL 的本地管道端点（不是网络服务）。
 *
 * 只有 `agent_start` 调 `ipc_start`；DllMain 不建线程/管道。第一版只实现 ping/status，
 * 帧格式与 `libs/game_ipc.py` 对齐；具体 op 表在 agent.h/ipc.c 与 Python OPS 两处，
 * 改一处必须改另一处。
 */
#ifndef AGENT_IPC_H
#define AGENT_IPC_H

/* 创建管道并启动接收线程。返回 0 = 线程已启动；非 0 = 失败（Win32 错误在 GetLastError）。 */
int ipc_start(void);

/* 停用请求：不 FreeLibrary；第一版不保证阻塞在 ConnectNamedPipe 的线程立刻退出。 */
void ipc_stop(void);

#endif
