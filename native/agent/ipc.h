/* 游戏内 DLL 的本地管道端点（不是网络服务）。
 *
 * 只有 `agent_start` 调 `ipc_start`；DllMain 不建线程/管道。帧格式与 `libs/game_ipc.py` 对齐；
 * op 表在 agent.h/ipc.c 与 Python OPS 两处，改一处必须改另一处；安全边界（DACL、客户端校验）
 * 与 op 语义见 spec §7/§9。
 */
#ifndef AGENT_IPC_H
#define AGENT_IPC_H

/* 创建管道并启动接收线程。返回 0 = 线程已启动；非 0 = 失败（Win32 错误在 GetLastError）。
   管道只接受本会话、当前用户的客户端：显式 DACL 或自身身份拿不到时**直接失败**，不退回
   一个说不清内容的安全描述符。 */
int ipc_start(void);

/* 停用请求：不 FreeLibrary；第一版不保证阻塞在 ConnectNamedPipe 的线程立刻退出。 */
void ipc_stop(void);

#endif
