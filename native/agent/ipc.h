/* 游戏内 DLL 的本地管道端点（不是网络服务）。
 *
 * 只有 `agent_start` 调 `ipc_start`；DllMain 不建线程/管道。帧格式与 `libs/game_ipc.py` 对齐；
 * op 表在 agent.h/ipc.c 与 Python OPS 两处，改一处必须改另一处；安全边界（DACL、客户端校验）
 * 与 op 语义见 spec §7/§9。
 */
#ifndef AGENT_IPC_H
#define AGENT_IPC_H

/* 帧头里的协议版本：与 `libs/game_ipc.py` 的 PROTOCOL_VERSION 同值，两边对不上客户端报
   `IpcProtocolMismatch`。agent 侧的唯一拼写处 —— 设施启动时也按它填 tc_config。

   v2：hello 不再带 profile_id，status 的 targets[] 换成 points[]（逐点多了 kind）。
   这是破坏性变更：v1 客户端会把「读到没有的键」当成空表，而不是报错。 */
#define IPC_VERSION 2

/* 创建管道并启动接收线程。返回 0 = 线程已启动；非 0 = 失败（Win32 错误在 GetLastError）。
   管道只接受本会话、当前用户的客户端：显式 DACL 或自身身份拿不到时**直接失败**，不退回
   一个说不清内容的安全描述符。 */
int ipc_start(void);

/* 停用请求：不 FreeLibrary；第一版不保证阻塞在 ConnectNamedPipe 的线程立刻退出。 */
void ipc_stop(void);

#endif
