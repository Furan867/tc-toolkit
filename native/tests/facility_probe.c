/* facility_probe：最小的"产品 dll"，用来证明"点表 + dispatch + facility"这条链在进程里真能装上 hook。
 *
 * 导出名与签名跟 tc_agent.dll 一样（见 agent.h），因为 loader 只按名字 `agent_start` 远端调用、
 * 不关心被调的是哪个产品 —— 于是这份探针不需要碰 loader 就能被注入器驱动起来。
 *
 * 每一步的返回值都写进固定路径的 log：验收就是读那个文件，不看返回值猜。
 */
#include "agent.h" /* agent_start 的签名与导出名：loader 按名字找入口，抄一份就可能抄错 */
#include "capture.h"
#include "facility.h"
#include "ipc.h"
#include "pump.h"

#include <windows.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

/* 固定路径，不跟 loader 给的 cfg 走：验收要知道去哪看文件，而"日志路径怎么来"不该成为
   被验证项的一部分（真机跑时不改 loader 参数也能看）。 */
#define PROBE_LOG_PATH "C:\\Users\\Furan\\AppData\\Local\\Temp\\probe-breadcrumb.log"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        /* 这里在 loader lock 里：LoadLibrary / 建线程 / 文件 I/O 会死锁或拖慢整个游戏启动，
           所以除关线程通知外一个字都不做。装配全在 agent_start（facility.h 的调用约定）。 */
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

/* 一行一次 open/append/close：探针不做缓冲，崩在 handler 里也要留下之前那几行。
   截断的行是错的行，宁可不写。 */
static void probe_log(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= sizeof line) return;

    HANDLE file = CreateFileA(PROBE_LOG_PATH, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    (void)WriteFile(file, line, (DWORD)n, &written, NULL);
    CloseHandle(file);
}

/* 两个点的签名见 points_gen.c：sim.preorder 是 8 个指针，sim.parse_state 是 ptr,int,int,ptr。 */
static void on_preorder(tc_call* c) {
    probe_log("hit sim.preorder attached=%d a0=%p a1=%p\n", tc_attached("sim.preorder"),
              tc_arg_ptr(c, 0), tc_arg_ptr(c, 1));
    tc_call_next(c);
}

static void on_parse_state(tc_call* c) {
    /* 第 2 个实参在签名里是 int，这里仍用 tc_arg_ptr 打槽位值：只看它是多少、在不在变，
       不当指针解引用。 */
    probe_log("hit sim.parse_state attached=%d a0=%p a1=%p\n", tc_attached("sim.parse_state"),
              tc_arg_ptr(c, 0), tc_arg_ptr(c, 1));
    tc_call_next(c);
}

static int probe_register(void) {
    /* 两个点都用 TC_REPLACE，但 handler 里调 tc_call_next、不改写返回值——行为与 observe
       等价，走的是 replace 分支。这样一次关卡能同时验「单点 replace」与「同时 replace 两个点」。 */
    int preorder = tc_attach("sim.preorder", TC_REPLACE, &on_preorder);
    probe_log("attach sim.preorder=%d\n", preorder);
    int parse_state = tc_attach("sim.parse_state", TC_REPLACE, &on_parse_state);
    probe_log("attach sim.parse_state=%d\n", parse_state);
    /* 两个纯函数点：TC_CALL 不装 detour，只把 next 指向函数本身，供 agent_cli call 验证
       成功路径。它们没有 handler，也不该有——call 模式从不走 handler。 */
    int rotl = tc_attach("sim.rotl", TC_CALL, NULL);
    probe_log("attach sim.rotl=%d\n", rotl);
    int vmax = tc_attach("sim.max", TC_CALL, NULL);
    probe_log("attach sim.max=%d\n", vmax);
    /* 恒回 0：注册函数返回非 0，设施会一个 detour 都不装（facility.c 的 TC_FACILITY_ERR_REG），
       那样第二个点的结果就看不见了。码已经写进 log，由人判读。 */
    return 0;
}

AGENT_EXPORT int agent_start(const char* cfg) {
    /* cfg 是 loader 给的面包屑路径；探针不用它定位日志，只原样记一行 —— 这一行证明"确实是
       loader 按名字调进来的"，而不是谁手敲的。 */
    probe_log("probe agent_start pid=%lu cfg=%s\n", (unsigned long)GetCurrentProcessId(),
              cfg != NULL ? cfg : "(null)");

    /* 设施只读 log_path（facility.c 的入参校验），其余字段是 agent 壳那侧的东西：产品不猜，
       给 0/NULL 就是能编过且不假装知道（facility.h "由 loader 写进 cfg，产品不猜这些值"）。 */
    const tc_config facility_cfg = {
        .pipe_name = NULL,
        .capture_root = NULL,
        .log_path = PROBE_LOG_PATH,
        .protocol_version = 0u,
    };

    /* capture 与 IPC 是设施的一部分，不是 agent 壳的专利：探针要看真实记录，就得自己起。
       agent_capture_init 的入参是 cfg 路径（capture.jsonl 落同目录）。 */
    (void)agent_capture_init(cfg);
    (void)agent_pump_init();

    int rc = tc_facility_start(&facility_cfg, &probe_register);
    /* 注册期的 tc_attach 正常只回 2（detour 还没装）；"到底装上了没有"要看启动完成后的
       tc_attached（facility.h 的 tc_attached 注释），所以这一行才是关键证据。 */
    probe_log("probe facility_rc=%d attached_preorder=%d attached_parse_state=%d\n", rc,
              tc_attached("sim.preorder"), tc_attached("sim.parse_state"));
    if (rc == 0) {
        int ipc = ipc_start();
        probe_log("probe ipc_start=%d\n", ipc);
    }
    return rc;
}
