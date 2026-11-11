/* 游戏进程内 agent 壳的导出面与返回码。
 *
 * DllMain 不做事（spec §5.3）：初始化与停用一律从这两个导出进 —— loader 在 LoadLibrary
 * 返回之后才调用，所以「agent 没起来」不会连累游戏启动。
 *
 * 只对 agent 自己的 C 壳有用：loader 侧是按名字 GetProcAddress（不走导入库），
 * 所以这里没有 `dllimport` 那一半；它只需要常量与签名（见 native/loader/loader.c）。
 */
#ifndef AGENT_H
#define AGENT_H

#define AGENT_EXPORT __declspec(dllexport)

/* 导出名：loader 按名字找入口，名字写错只会得到 GetProcAddress 返回 NULL。 */
#define AGENT_START_NAME "agent_start"
/* 本地管道名：本机 `\.\pipe\` 下，不是网络端口；loader 按同一个模板写发现文件。 */
#define AGENT_PIPE_NAME_FMT "\\\\.\\pipe\\tc_agent_%lu"

/* cfg 同目录的画像文件名：loader 往里面写画像 JSON 的**绝对路径**，`agent_start` 读它（spec §9：
   画像经 AgentConfig 传进来，agent 不自己找）。名字只在这里定义一处 —— 写方与读方各写一份
   字面量，迟早会错开，而错开的表现是「画像一直读不到」。 */
#define AGENT_PROFILE_MARKER_NAME "agent.profile"

#define AGENT_OK 0
#define AGENT_ERR_NO_CONFIG 1        /* cfg 是 NULL / 空串 */
#define AGENT_ERR_NOT_LOADED 2       /* DllMain 还没跑过（不是 loader 加载进来的） */
#define AGENT_ERR_ALREADY_STARTED 3  /* 已经启动过 */
#define AGENT_ERR_BREADCRUMB 4       /* 面包屑写不出来；Win32 错误码在 GetLastError */
#define AGENT_ERR_IPC 5               /* 本地管道端点起不来；Win32 错误码在 GetLastError */
/* 设施起不来：点表校验 / 产品注册 / 面包屑任一步失败。具体哪一步在 GetLastError（值是
   facility.c 的 tc_facility_result）—— 字段名一个不差地报出来，调用方才不会去查错的那一层。 */
#define AGENT_ERR_FACILITY 6

/* v1 的 `cfg` 是**面包屑的完整路径**（约定 `tmp/agent/<pid>_<starttime>/agent_start.txt`）：
 * 路径由 loader 侧解析并建好目录，agent 不自己猜 tmp/（spec §5.3）。
 * 将来这里换成 `AgentConfig*`（捕获根 / 管道名 / 画像 / 日志），签名一起改 —— 现在没有第二份消费者，
 * 不必先摆一个结构体出来。
 * 返回 AGENT_OK = 启动成功；其余见上面的错误码。v1 会建本地 ping/status 管道，不装 hook、不做 capture。 */
AGENT_EXPORT int agent_start(const char* cfg);

/* 停用：不 FreeLibrary、不恢复任何入口字节（spec §6.2 / §12）。可以重复调用。 */
AGENT_EXPORT void agent_stop(void);

#endif
