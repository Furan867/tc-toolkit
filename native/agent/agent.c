/* 游戏进程内 agent 壳（v1 骨架）。
 *
 * 本文件兑现 spec §5.3 的初始化契约：DllMain 什么都不做，`agent_start` 校验入参、读 loader 放的
 * 画像、写一条面包屑、起本地管道。画像只读进内存供 `status` 报 target 表；hook 安装、pump、
 * capture 都还没有 —— 这一版先让「画像对没对上、表里有哪些 target」在进程外可见。
 */
#include "agent.h"

#include "capture.h"
#include "hooks.h"
#include "pump.h"
#include "ipc.h"
#include "profile.h"

#include <windows.h>

#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* 只有 DllMain 写它；agent_start 用它确认「这个 dll 是 loader 加载进来的」。
   其余全局状态也在 DllMain 里一并清 —— spec §5.3 允许 DllMain 干的三件事之一。 */
static HINSTANCE g_instance = NULL;
static LONG g_running = 0;

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        /* 这里在 loader lock 里：LoadLibrary / GetProcAddress / 建线程 / 文件 I/O / 取锁
           全会死锁或拖慢整个进程启动（spec §5.3 明令禁止），所以一个字都不多做。 */
        g_instance = instance;
        DisableThreadLibraryCalls(instance);
        g_running = 0;
    }
    return TRUE;
}

/* cfg 同目录的 `agent.profile`：画像路径只从 loader 给的地方读，agent 不自己猜 `tmp/` /
   `data/`（spec §5.3）。cfg 没有父目录 = 调用方给的不是绝对路径，直接报没有画像。 */
static int profile_marker_path(const char* cfg, char* out, size_t cap) {
    const char* slash = strrchr(cfg, '\\');
    if (slash == NULL) return 0;
    size_t dir_len = (size_t)(slash - cfg) + 1;
    size_t name_len = strlen(AGENT_PROFILE_MARKER_NAME);
    if (dir_len + name_len + 1 > cap) return 0;
    memcpy(out, cfg, dir_len);
    memcpy(out + dir_len, AGENT_PROFILE_MARKER_NAME, name_len + 1);
    return 1;
}

/* 面包屑：崩溃后靠这一行归因「agent 起来了没有、画像是什么、装了几个 hook」（spec §10）。
   「画像坏了」与「画像没给」都要能看出来 —— 处置相同（一个 hook 都不装），现场完全不同。
   目录**不在这里建** —— 捕获根 `tmp/agent/<pid>_<starttime>/` 归 libs/paths.py 唯一解析、loader 侧
   建好后再经 cfg 传进来；agent 自己去猜 tmp/ 就破了 §5.3 的注入约定。 */
static int write_breadcrumb(const char* path, int profile_state) {
    const agent_profile* profile = agent_profile_current();
    char line[192];
    int n;
    if (profile != NULL) {
        n = snprintf(line, sizeof line,
                     "agent_start pid=%lu tid=%lu profile=%s targets=%lu hooks=0\n",
                     (unsigned long)GetCurrentProcessId(),
                     (unsigned long)GetCurrentThreadId(), profile->profile_id,
                     (unsigned long)profile->target_count);
    } else {
        n = snprintf(line, sizeof line,
                     "agent_start pid=%lu tid=%lu profile=none reason=%s hooks=0\n",
                     (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(),
                     agent_profile_reason(profile_state));
    }
    if (n <= 0 || (size_t)n >= sizeof line) return AGENT_ERR_BREADCRUMB;

    HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return AGENT_ERR_BREADCRUMB;

    DWORD written = 0;
    BOOL ok = WriteFile(file, line, (DWORD)n, &written, NULL);
    /* CloseHandle 成功时不动 GetLastError，但失败时会盖掉 —— 先把要报的那个接住。 */
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok || written != (DWORD)n) {
        SetLastError(err);
        return AGENT_ERR_BREADCRUMB;
    }
    return AGENT_OK;
}

int agent_start(const char* cfg) {
    if (g_instance == NULL) return AGENT_ERR_NOT_LOADED;
    if (cfg == NULL || cfg[0] == '\0') return AGENT_ERR_NO_CONFIG;
    if (InterlockedCompareExchange(&g_running, 1, 0) != 0) return AGENT_ERR_ALREADY_STARTED;

    /* 画像先读：读不到或解析不了就一个 hook 都不装（§9「画像未知：不装 hook，返回 unsupported」）。
       这不算启动失败 —— 管道照起，`status` 报 profile_error，调用方看得见「agent 在、画像不可用」。 */
    char marker[MAX_PATH];
    int profile_state = AGENT_PROFILE_ERR_PATH;
    if (profile_marker_path(cfg, marker, sizeof marker)) profile_state = agent_profile_load(marker);

    int rc = write_breadcrumb(cfg, profile_state);
    if (rc != AGENT_OK) {
        /* 写不出面包屑也算启动失败：没痕迹的 agent 比没装更糟，调用方至少要能看见这件事
           （spec §9「不静默降级」）。 */
        InterlockedExchange(&g_running, 0);
        return rc;
    }
    (void)agent_capture_init(cfg);
    (void)agent_pump_init();
    if (agent_profile_current() != NULL) {
        (void)agent_hooks_install(agent_profile_current());
    }
    if (ipc_start() != 0) {
        InterlockedExchange(&g_running, 0);
        return AGENT_ERR_IPC;
    }
    return AGENT_OK;
}

void agent_stop(void) {
    /* 先 disarm，再 flush；不释放 capture ring，因为 detour 仍可能命中（v1 不硬卸载）。
       IPC 单独停，agent.stop IPC 只做 disable + flush，保持 status 仍可达。 */
    agent_hooks_disable();
    agent_capture_flush();
    ipc_stop();
    InterlockedExchange(&g_running, 0);
}
