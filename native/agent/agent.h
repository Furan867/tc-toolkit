/* 游戏进程内设施与 loader 之间共享的常量。
 *
 * 入口在 `facility.h`（`tc_facility_main`）；这个头只剩「两边必须一致的名字」，写错的表现是
 * GetProcAddress 返回 NULL 或管道连不上，都很难从现象反推。
 */
#ifndef AGENT_H
#define AGENT_H

/* 远端入口的导出名。loader 按名字 GetProcAddress，不走导入库。 */
#define AGENT_START_NAME "tc_facility_main"

/* 本地管道名：本机 `\.\pipe\` 下，不是网络端口；loader 按同一个模板生成并连它。 */
#define AGENT_PIPE_NAME_FMT "\\\\.\\pipe\\tc_agent_%lu"

#endif /* AGENT_H */
