/* 外部程序接口：管道协议里**跨进程必须一致**的那些字节。
 *
 * 读者是 `libs/game_ipc.py` 这类进程外客户端，以及 loader。只放常量 —— 不造结构体，也不造
 * 错误码枚举：
 *   - 帧头是**线上字节**的排布，不是内存布局。写成 struct 就得担心对齐、padding 与端序，
 *     而线上格式里的字段本来就是一个一个 put_u16/put_u32 写出去的。
 *   - 错误码是 JSON 里的字符串，不是 C 枚举值；枚举会让人以为改头文件就能改协议。
 *
 * 与 `libs/game_ipc.py` 的 PROTOCOL_VERSION / OPS / 错误码是**两份并存的同一件事**：
 * 跨语言没有共享定义的办法，只能靠判据比对（见本文件末尾关于错误码的那条注释）。
 */
#ifndef TC_FACILITY_WIRE_H
#define TC_FACILITY_WIRE_H

/* 帧头里的协议版本：与 `libs/game_ipc.py` 的 PROTOCOL_VERSION 同值，两边对不上客户端报
   `IpcProtocolMismatch`。这一处是 agent 侧的唯一拼写处 —— 设施启动时也按它填 tc_config。

   v3：status 的 points[] 多了 owner；新增 products / product.disable / product.enable /
   capture.flush；agent.stop 移除（全局停止不存在了）。 */
#define IPC_VERSION 3

/* 一帧的上限与帧头长度：total_len 里已经含帧头，所以 payload 上限是 IPC_MAX_FRAME -
   IPC_HEADER_SIZE。超了由收发两端分别拒绝（短读/短写循环按这个长度循环）。 */
#define IPC_MAX_FRAME   (64u * 1024u)
#define IPC_HEADER_SIZE 12u

/* 帧头字段的**线上偏移**：`[4B total_len][1B version][1B op][2B flags][4B request_id]`。
   具名常量的意义是不让人再去数 `header[5]` 是哪个字段 —— 数错一次就是「op 看起来对、flags
   莫名其妙」，而这种帧照旧能收发。 */
#define TC_WIRE_HDR_TOTAL      0u
#define TC_WIRE_HDR_VERSION    4u
#define TC_WIRE_HDR_OP         5u
#define TC_WIRE_HDR_FLAGS      6u
#define TC_WIRE_HDR_REQUEST_ID 8u

/* op 码。与 `libs/game_ipc.py` 的 OPS 一一对应，改一处必须改另一处。 */
#define IPC_OP_HELLO           1u
#define IPC_OP_PING            2u
#define IPC_OP_STATUS          3u
#define IPC_OP_POINTS_ENABLE   4u
#define IPC_OP_POINTS_DISABLE  5u
#define IPC_OP_CAPTURE_READ    6u
#define IPC_OP_CALL            7u
#define IPC_OP_CALL_POLL       8u
#define IPC_OP_CALL_CANCEL     9u
/* 10 是 v3 移除的 `agent.stop`（全局停止不存在了）：**留空不复用** —— 复用它会让「新客户端对
   旧 agent」错位一个码，而不是在帧头版本上就断开。Python 的 OPS 里同一句话。 */
#define IPC_OP_PRODUCTS        11u
#define IPC_OP_PRODUCT_DISABLE 12u
#define IPC_OP_PRODUCT_ENABLE  13u
#define IPC_OP_CAPTURE_FLUSH   14u

/* 本地管道名：本机 `\.\pipe\` 下，不是网络端口。写错的表现是「连不上」，与「agent 没起来」
   从现象上分不开。 */
#define AGENT_PIPE_NAME_FMT "\\\\.\\pipe\\tc_agent_%lu"

/* 客户端**必须**带的安全位：只做身份识别（Identification），不要模拟（Impersonation）。

   两个值就是 Win32 的 `SECURITY_SQOS_PRESENT`（winbase.h）与
   `SECURITY_IDENTIFICATION`（= SecurityIdentification << 16）。这里写死数值而不是 include
   <windows.h>，是为了让这个头能被最小的外部程序单独 include。

   不给这两个位的后果：管道名里带 pid、可以猜，也能被抢先建 —— 客户端会连到一个假冒的服务端，
   把请求（含 `call` 的别名与实参）交给对方。带上它们之后，服务端进程会被校验成「同一个
   登录身份」，对方拿不到可冒用的句柄。 */
#define TC_WIRE_CLIENT_SQOS_PRESENT   0x00100000u
#define TC_WIRE_CLIENT_IDENTIFICATION 0x00010000u
#define TC_WIRE_CLIENT_SECURITY_FLAGS \
    (TC_WIRE_CLIENT_SQOS_PRESENT | TC_WIRE_CLIENT_IDENTIFICATION)

/* 响应 JSON 里 `error` 字段的取值。**本轮只加定义、不动实现**：`ipc.c` 里仍是手写字面量。
   两份并存是故意的 —— 这一轮改的是接口（谁能 include 什么），不改协议行为；把 40 处字面量
   换成宏属于「碰了就会让产物字节变」的改动，与 md5 判据相斥。宏与实现的实际拼写靠一条测试
   比对（第 3 步补），漂了就在那里断。

   注意其中几组**语义重叠**，是既存行为、本轮不动：「点表里没这个别名」在 points 路径报
   `unknown_alias`、在 call 路径报 `bad_alias`；`pump_missing` 与 `queue_full` 都是「投不进
   队列」，只有前者是「pump 没装」。 */
#define TC_WIRE_ERR_ARG                    "arg"
#define TC_WIRE_ERR_BAD_ALIAS              "bad_alias"
#define TC_WIRE_ERR_UNKNOWN_ALIAS          "unknown_alias"
#define TC_WIRE_ERR_BAD_ARGS               "bad_args"
#define TC_WIRE_ERR_BUSY                   "busy"
#define TC_WIRE_ERR_PHASE                  "phase"
#define TC_WIRE_ERR_QUEUE_FULL             "queue_full"
#define TC_WIRE_ERR_NOT_CALLABLE           "not_callable"
#define TC_WIRE_ERR_PUMP_MISSING           "pump_missing"
#define TC_WIRE_ERR_PUMP_STALLED           "pump_stalled"
#define TC_WIRE_ERR_TIMEOUT                "timeout"
#define TC_WIRE_ERR_STATUS_OVERFLOW        "status_overflow"
#define TC_WIRE_ERR_PRODUCTS_OVERFLOW      "products_overflow"
#define TC_WIRE_ERR_HELLO_OVERFLOW         "hello_overflow"
#define TC_WIRE_ERR_CAPTURE_OVERFLOW       "capture_overflow"
#define TC_WIRE_ERR_FLUSH_FAILED           "flush_failed"
#define TC_WIRE_ERR_PROTOCOL_MISMATCH      "protocol_mismatch"
#define TC_WIRE_ERR_UNSUPPORTED_TARGET     "unsupported_target"
#define TC_WIRE_ERR_UNIMPLEMENTED_ASYNC_CALL "unimplemented_async_call"
#define TC_WIRE_ERR_UNKNOWN_OP             "unknown_op"

#endif /* TC_FACILITY_WIRE_H */
