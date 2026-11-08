/* 游戏进程内 agent 壳（v1 骨架）。
 *
 * 本文件现在只兑现 spec §5.3 的初始化契约：DllMain 什么都不做，`agent_start` 校验入参后写一条
 * 面包屑就返回。hook 安装、pump、capture、IPC 都还没有 —— 先让「加载得进、起得来、有痕迹」这条
 * 路成立，再往上加东西。
 */
#include "agent.h"

#include "ipc.h"

#include <windows.h>

#include <stddef.h>
#include <stdio.h>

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

/* 面包屑：崩溃后靠这一行归因「agent 起来了没有、画像是什么、装了几个 hook」（spec §10）。
   目录**不在这里建** —— 捕获根 `tmp/agent/<pid>_<starttime>/` 归 libs/paths.py 唯一解析、loader 侧
   建好后再经 cfg 传进来；agent 自己去猜 tmp/ 就破了 §5.3 的注入约定。 */
static int write_breadcrumb(const char* path) {
    char line[192];
    int n = snprintf(line, sizeof line, "agent_start pid=%lu tid=%lu profile=none hooks=0\n",
                     (unsigned long)GetCurrentProcessId(),
                     (unsigned long)GetCurrentThreadId());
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

    int rc = write_breadcrumb(cfg);
    if (rc != AGENT_OK) {
        /* 写不出面包屑也算启动失败：没痕迹的 agent 比没装更糟，调用方至少要能看见这件事
           （spec §9「不静默降级」）。 */
        InterlockedExchange(&g_running, 0);
        return rc;
    }
    if (ipc_start() != 0) {
        InterlockedExchange(&g_running, 0);
        return AGENT_ERR_IPC;
    }
    return AGENT_OK;
}

void agent_stop(void) {
    ipc_stop();
    InterlockedExchange(&g_running, 0);
}
