/* 游戏进程内设施与 loader 之间共享的常量。
 *
 * 入口在 `facility_host.h`（`tc_facility_main`）；管道名模板已搬到 `facility_wire.h`
 * —— 那是外部程序（含 loader）与 agent 共享的线上契约，这个头只留「loader 按名字找入口」
 * 这一件不属于协议的约定。
 */
#ifndef AGENT_H
#define AGENT_H

/* 远端入口的导出名。loader 按名字 GetProcAddress，不走导入库。 */
#define AGENT_START_NAME "tc_facility_main"

#endif /* AGENT_H */
