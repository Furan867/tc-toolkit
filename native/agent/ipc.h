/* 游戏内 DLL 的本地管道端点（不是网络服务）。
 *
 * 入口分两段：`ipc_pipe_open` 只建管道（启动第 5 步，needs 判据要看它成不成），
 * `ipc_thread_start` 才起接收线程（第 12 步，表已冻结）。合成一个函数的话，管道建好到线程起来
 * 之间的窗口里，claim 还没冻结——但产品已经能通过 other 途径调进来。
 *
 * 帧格式与 `libs/game_ipc.py` 对齐；op 表在 ipc.c 与 Python OPS 两处，改一处必须改另一处；
 * 安全边界（DACL、客户端校验）与 op 语义见 spec §7/§9。
 */
#ifndef AGENT_IPC_H
#define AGENT_IPC_H

/* 帧头里的协议版本：与 `libs/game_ipc.py` 的 PROTOCOL_VERSION 同值，两边对不上客户端报
   `IpcProtocolMismatch`。agent 侧的唯一拼写处 —— 设施启动时也按它填 tc_config。

   v3：status 的 points[] 多了 owner；新增 products / product.disable / product.enable /
   capture.flush；agent.stop 移除（全局停止不存在了）。 */
#define IPC_VERSION 3

/* 建管道。返回 0 = 端点已就绪；非 0 = 失败（Win32 错误在 GetLastError）。
   管道只接受本会话、当前用户的客户端：显式 DACL 或自身身份拿不到时**直接失败**，不退回
   一个说不清内容的安全描述符。 */
int ipc_pipe_open(void);

/* 起接收线程。返回 0 = 线程已启动；非 0 = 失败（Win32 错误在 GetLastError）。 */
int ipc_thread_start(void);

/* 停用请求：不 FreeLibrary；第一版不保证阻塞在 ConnectNamedPipe 的线程立刻退出。 */
void ipc_stop(void);

#endif
