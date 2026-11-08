/* 真实游戏函数的 hook 安装层：只做“记录调用并转发”，不做拓扑/仿真控制。
 *
 * `parse_state` / `preorder` / `jit` 在 EXE 里；`pump`（`igEnd`）在 game_engine.dll 里，
 * RVA 一律相对画像里写的 `module`（§6.2 按模块取基址）。所有 detour 都只计数 + 写一条
 * capture record 并调 trampoline：不排队、不掉参数、不调用任何其他游戏函数。
 *
 * 安装时机是 `agent_start`：loader 注入时目标线程仍是挂起的（--exe 用 CREATE_SUSPENDED，
 * --pid 先暂停全部线程），所以这里不需要再暂停线程；不要从 IPC 线程调用本模块。
 * 失败只记录，不让 agent_start 失败：status 会逐 target 报 unavailable。
 */
#ifndef AGENT_HOOKS_H
#define AGENT_HOOKS_H

#include "profile.h"

/* 按画像里的 target 表安装可 hook 的项。返回成功安装数；0 也可能表示一个都不可用。 */
int agent_hooks_install(const agent_profile* profile);

/* 当前已安装的 hook 名（最多 max 个）。返回写入数量。 */
size_t agent_hooks_names(const char** names, size_t max);

/* 某个 target 是否装了、命中多少次；没装返回 0。 */
int agent_hooks_installed(const char* name);
uint64_t agent_hooks_count(const char* name);

/* 停用观察，不恢复入口字节（disarm）：detour 直接转发原函数。仍算已安装。 */
void agent_hooks_disable(void);
void agent_hooks_enable(void);
int agent_hooks_enabled(void);

#endif
