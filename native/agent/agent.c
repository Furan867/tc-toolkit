/* 游戏进程内 agent 壳。
 *
 * 本文件兑现 spec §5.3 的初始化契约：DllMain 什么都不做，`agent_start` 校验入参、起 capture/pump、
 * 把启动交给设施（`tc_facility_start`：解析点表 → 帧点由设施自己接管 → 写面包屑），最后起本地管道。
 * 本文件不认识任何函数名 —— 点位、序言、签名都在生成出来的点表里，加一个点不改这里。
 */
#include "agent.h"

#include "capture.h"
#include "facility.h"
#include "ipc.h"
#include "pump.h"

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

/* agent.dll 没有产品：点表里那个帧点由设施自己接管（泵是设施内部机制，产品不参与），所以这里
   一个点都不登记。`tc_facility_start` 要求 reg 非 NULL，才需要一个空实现。 */
static int internal_register(void) { return 0; }

/* 捕获根 = cfg 同目录的目录路径：cfg 是 loader 解析好的面包屑文件绝对路径，同目录就是这份实例
   的产物目录（capture.jsonl、面包屑都在里面）。cfg 没有父目录 = 调用方给的不是绝对路径，给空串
   —— agent 自己去猜 tmp/ 就破了 §5.3 的注入约定。 */
static void cfg_dir(const char* cfg, char* out, size_t cap) {
    out[0] = '\0';
    const char* slash = strrchr(cfg, '\\');
    if (slash == NULL) return;
    size_t dir_len = (size_t)(slash - cfg); /* 不含末尾那个反斜杠 */
    if (dir_len == 0 || dir_len >= cap) return;
    memcpy(out, cfg, dir_len);
    out[dir_len] = '\0';
}

int agent_start(const char* cfg) {
    if (g_instance == NULL) return AGENT_ERR_NOT_LOADED;
    if (cfg == NULL || cfg[0] == '\0') return AGENT_ERR_NO_CONFIG;
    if (InterlockedCompareExchange(&g_running, 1, 0) != 0) return AGENT_ERR_ALREADY_STARTED;

    (void)agent_capture_init(cfg);
    (void)agent_pump_init();

    /* 三个路径全从 loader 写进来的 cfg 派生（spec §5.3：agent 不猜这些值）。`log_path` 就是 cfg
       本身 —— 面包屑由设施写（`facility_start ... installed= names=`），agent 不再写第二行：两个
       来源写同一个文件时，崩溃现场会出现两套互相矛盾的 `installed=`。 */
    char capture_root[MAX_PATH];
    char pipe_name[64];
    cfg_dir(cfg, capture_root, sizeof capture_root);
    (void)snprintf(pipe_name, sizeof pipe_name, AGENT_PIPE_NAME_FMT,
                   (unsigned long)GetCurrentProcessId());
    tc_config facility_cfg;
    facility_cfg.pipe_name = pipe_name;
    facility_cfg.capture_root = capture_root;
    facility_cfg.log_path = cfg;
    facility_cfg.protocol_version = IPC_VERSION;

    int facility_rc = tc_facility_start(&facility_cfg, &internal_register);
    if (facility_rc != 0) {
        /* 点表校验 / 注册 / 面包屑任一步失败都是「起不来」：没痕迹的 agent 比没装更糟
           （spec §9「不静默降级」）。具体哪一步留在 GetLastError（见 AGENT_ERR_FACILITY）。 */
        SetLastError((DWORD)facility_rc);
        InterlockedExchange(&g_running, 0);
        return AGENT_ERR_FACILITY;
    }
    if (ipc_start() != 0) {
        InterlockedExchange(&g_running, 0);
        return AGENT_ERR_IPC;
    }
    return AGENT_OK;
}

void agent_stop(void) {
    /* 先把点全停用，再 flush；不释放 capture ring，因为 detour 仍可能命中（v1 不硬卸载）。
       IPC 单独停，agent.stop IPC 只做 disable + flush，保持 status 仍可达。 */
    tc_facility_disable_all();
    agent_capture_flush();
    ipc_stop();
    InterlockedExchange(&g_running, 0);
}
