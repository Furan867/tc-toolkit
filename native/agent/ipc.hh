/* 游戏内 DLL 的本地管道端点（不是网络服务）。
 *
 * 入口分两段：`ipc_pipe_open` 只建管道（启动第 5 步，needs 判据要看它成不成），
 * `ipc_thread_start` 才起接收线程（第 12 步，表已冻结）。合成一个函数的话，管道建好到线程起来
 * 之间的窗口里，claim 还没冻结——但产品已经能通过 other 途径调进来。
 *
 * 这个头只给**设施内部**（谁在进程里实现服务端）。帧格式、op 表、管道名、客户端安全位都在
 * `facility_wire.h`：那是与外部程序共享的线上契约，与服务端实现分成两个头。
 * 安全边界（DACL、客户端校验）与 op 语义见 spec §7/§9。
 */
#ifndef AGENT_IPC_H
#define AGENT_IPC_H

#include "facility_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 建管道。返回 0 = 端点已就绪；非 0 = 失败（Win32 错误在 GetLastError）。
   管道只接受本会话、当前用户的客户端：显式 DACL 或自身身份拿不到时**直接失败**，不退回
   一个说不清内容的安全描述符。 */
int ipc_pipe_open(void);

/* 起接收线程。返回 0 = 线程已启动；非 0 = 失败（Win32 错误在 GetLastError）。 */
int ipc_thread_start(void);

/* 停用请求：不 FreeLibrary；第一版不保证阻塞在 ConnectNamedPipe 的线程立刻退出。 */
void ipc_stop(void);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif
