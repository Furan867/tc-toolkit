/* 设施层的启动与装配：把编译期点表变成「进程里真的挂着的 detour + 一张能查的状态表」。
 *
 * 本文件是 spec §7 时序的落点：解析地址 → 调产品注册函数 → **注册完**再装 detour → 写面包屑。
 * 顺序不能换：先装后注册会留下「点已被拦、dispatch 里还没有 handler」的窗口，那一刻的调用
 * 会把原实现吞掉（binding 里 next 是 NULL，tc_call_next 什么都不做）。
 *
 * 这里不认识游戏：点名只从 `k_points[i].alias` 取，模块只按 `tc_module` 枚举取基址，
 * 参数怎么进 dispatch 由点表里的 thunk 负责。加一个点不改本文件。
 *
 * 本文件不在 DllMain 路径上：`tc_facility_start` 只由 loader 在远端线程上调（spec §5.3）。
 * 不起线程、不碰堆 —— 状态全在这个文件里的静态表。
 */
#include "facility.h"

#include "dispatch.h" /* tc_dispatch_bind：绑定的唯一入口 */
#include "hook.h"     /* forward_hook_install：改入口字节的机制层 */
#include "points.h"
#include "pump.h" /* agent_pump_tick：帧点（TC_POINT_FRAME）的消费者 */

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* tc_facility_start 的返回码。facility.h 冻结时只定了 0/负的含义没定具体值，这里给一组本文件
 * 的约定，0 = 起来了，其余是「起不来」的原因（与 agent.h 的 AGENT_ERR_* 同一口径）。 */
typedef enum {
    TC_FACILITY_OK = 0,
    TC_FACILITY_ERR_ARG = 1,     /* cfg / reg 不全：没有 log_path 就留不下痕迹，不如不装 */
    TC_FACILITY_ERR_STARTED = 2, /* 已经启动过；不重入 */
    TC_FACILITY_ERR_TABLE = 3,   /* 点表比本文件的静态表长 */
    TC_FACILITY_ERR_BUILD = 4,   /* 点表与我们所在的这份构建不是同一份 */
    TC_FACILITY_ERR_REG = 5,     /* reg() 报错：一个 detour 都没装 */
    TC_FACILITY_ERR_TRACE = 6,   /* 面包屑写不出：调用方至少要能看见这件事（§10 不静默降级） */
} tc_facility_result;

/* 与 dispatch.c 的 TC_DISPATCH_MAX_POINTS 同值：点表比它长就一个点都不装（截断比报错危险，
 * 越界的 point_index 会被 dispatch 拒掉，那就成了「装上了但没人处理」）。 */
#define TC_FACILITY_MAX_POINTS 64

/* 进程里只能有一份设施。进程内的静态标志拦不住第二个 dll 实例 —— 那是另一份静态区；两个 pump
 * 叠起来时帧 tick 从 1800 次/秒涨到几十万次/秒，UI 再也回不来（docs/pitfalls.md）。
 *
 * 名字带 pid：`Local\` 只隔离到会话，不带 pid 会让同一会话里的**两个游戏进程**互相误伤。
 * loader 侧（loader.c 的 TC_FACILITY_MUTEX_NAME_FMT）按同一个格式串打开它，两处必须逐字一致。 */
#define TC_FACILITY_MUTEX_NAME_FMT "Local\\tc_facility_%lu"

typedef enum {
    TC_PHASE_IDLE = 0,        /* 没启动，也没有可用的点表 */
    TC_PHASE_REGISTERING = 1, /* 正在 reg()：只登记，不装 */
    TC_PHASE_READY = 2,       /* 装完了：能力集合从这里起固定（spec §5） */
} facility_phase;

/* 一个点的设施侧状态。下标就是 point_index（thunk 里那个 per-point 常量）；
 * 别名不复制一份 —— 点表是它的唯一拼写处。 */
typedef struct {
    void (*handler)(tc_call*);
    void* target;             /* 模块基址 + rva；模块没加载时 NULL */
    void* next;               /* 原实现入口：detour 的 trampoline，或（call 模式）函数本身 */
    forward_hook* hook;       /* 装上了才有；运行期不硬卸载（同 agent_stop 的口径） */
    tc_capability cap;
    unsigned bound;           /* 产品登记过 */
    unsigned installed;       /* 入口字节真的被改写了 */
    unsigned ready;           /* 已交给 dispatch；没交给它的点从游戏侧根本不会进来 */
    unsigned enabled;         /* 运行期启用位：0 = dispatch 跳过 handler（入口字节仍是 jmp） */
} facility_point;

static facility_point g_points[TC_FACILITY_MAX_POINTS];
static volatile LONG g_phase;
/* 抢到的互斥量句柄。**不在返回前关**：关掉对象就销毁了，下一个实例照样进得来。进程退出时由 OS
 * 回收；拒绝别人的那条路上关的是我们自己没留下的那个句柄（见 claim_instance_mutex）。 */
static HANDLE g_instance_mutex;

static int point_index(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return (int)i;
    }
    return -1;
}

/* 模块枚举 → 基址。取不到 = 模块没加载，那个点就不装 —— 不拿别的基址凑，猜出来的基址会把
 * detour 装到别处。 */
static HMODULE module_base(uint8_t module) {
    switch (module) {
    case TC_MOD_EXE: return GetModuleHandleA(NULL);
    case TC_MOD_GAME_ENGINE: return GetModuleHandleA("game_engine.dll");
    case TC_MOD_COMPILE: return GetModuleHandleA("compile.dll");
    default: return NULL;
    }
}

/* 当前进程里游戏 exe 的构建身份：从已映射的 PE 头读，与生成器读 exe 文件得到的是同一张头。
 *
 * 读不到（模块没加载 / 头不像 PE / 不是 PE32+）就返回错误，**不回退成「跳过校验」**：旧的
 * Steam buildid 校验正是回退成跳过，于是永远通过（那个值只在 appmanifest 里，进程内没有
 * 来源）。拿不到「我们是哪份构建」就不装点。 */
static int read_exe_pe_id(tc_pe_id* out) {
    HMODULE base = module_base(TC_MOD_EXE);
    if (base == NULL) return -1;
    const unsigned char* image = (const unsigned char*)base;

    /* e_lfanew 在 DOS 头 0x3C；PE 签名之后是 20 字节 COFF，紧跟 optional 头。
       SizeOfImage/CheckSum 的偏移按 PE32+ 写死，所以 magic 先校验，不对就不按经验往下读。 */
    uint32_t e_lfanew;
    memcpy(&e_lfanew, image + 0x3C, sizeof e_lfanew);
    const unsigned char* pe = image + e_lfanew;
    if (memcmp(pe, "PE\0\0", 4) != 0) return -1;
    const unsigned char* coff = pe + 4;
    const unsigned char* opt = coff + 20;

    uint16_t magic;
    memcpy(&magic, opt, sizeof magic);
    if (magic != 0x20bu) return -1;

    memcpy(&out->timestamp, coff + 4, sizeof out->timestamp);
    memcpy(&out->image_size, opt + 0x38, sizeof out->image_size);
    memcpy(&out->checksum, opt + 0x40, sizeof out->checksum);
    return 0;
}

/* 三个字段全等才算同一份构建。任一个不等，点表里的 RVA 就指向别的函数，
 * 不用逐点序言比对去碰运气。 */
static int pe_id_equal(const tc_pe_id* a, const tc_pe_id* b) {
    return a->image_size == b->image_size && a->timestamp == b->timestamp &&
           a->checksum == b->checksum;
}

/* 帧点的 handler：泵是设施内部的机制，产品不参与，所以它不写在任何产品里。
 *
 * tick 在前、原实现在后：`frame.tick` 返回 bool 且只写 al，返回值要透传就得靠 tc_call_next ——
 * 它调原实现并把返回值写回 call，thunk 再从 call 里取出来回给游戏。反过来的话本帧的队列要
 * 等下一帧才消费，而下一帧什么时候来不由我们定（窗口关了就没有了）。 */
static void frame_handler(tc_call* c) {
    agent_pump_tick();
    tc_call_next(c);
}

/* 把这一点的模式、handler 和 next 一起交给 dispatch。next 为 NULL 的 observe/replace 点不交：
 * 那等于「拦下却不执行原实现」，游戏会被吞掉一条调用。 */
static int bind_to_dispatch(unsigned index) {
    facility_point* p = &g_points[index];
    tc_point_binding binding;
    binding.sig = k_points[index].sig;
    binding.next = p->next;
    binding.cap = p->cap;
    binding.handler = p->handler;
    /* 先设启用位再交表：反过来的话，一个停用的点在 bind 与设位之间会有一次调用进到 handler，
       而产品已经被告知它关掉了。 */
    tc_dispatch_set_enabled(index, (int)p->enabled);
    int rc = tc_dispatch_bind(index, &binding);
    p->ready = rc == 3 ? 1u : 0u;
    return rc;
}

/* 装一个点的 detour。detour 就是点表里的 thunk，本文件因此没有任何按签名的代码。
 *
 * 序言比对在机制层做（forward_hook_install 逐字节 memcmp），但 memcmp 读的是目标进程内存：
 * RVA 落点未必已映射，所以先问 VirtualQuery，提交且盖住整段序言才碰。 */
static int install_detour(unsigned index) {
    const tc_point* pt = &k_points[index];
    facility_point* p = &g_points[index];
    if (pt->prologue == NULL || pt->thunk == NULL || pt->prologue_len < 5) return 0;
    if (p->target == NULL) return 0;

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(p->target, &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
        (uintptr_t)p->target + pt->prologue_len >
            (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        return 0;
    }

    void* original = NULL;
    forward_hook* hook = NULL;
    if (forward_hook_install(p->target, pt->thunk, pt->prologue, pt->prologue_len,
                             pt->prologue_len, &hook, &original) != 0) {
        return 0;
    }
    p->hook = hook;
    p->next = original;
    p->installed = 1;
    /* 入口改成 jmp 到 dispatch 拿到 handler 之间有一个窗口，绑定失败就必须当场撤回：留一个
       没人处理的 detour 比不装更糟（进 dispatch 后拿到 0，原实现不执行）。窗口本身落在注入窗
       内（spec §7 要求装/停 detour 时目标线程已暂停），这里只负责把它压到最短。 */
    if (bind_to_dispatch(index) != 3) {
        forward_hook_disable(hook);
        p->hook = NULL;
        p->next = NULL;
        p->installed = 0;
        return 0;
    }
    return 1;
}

/* 面包屑：崩溃/异常退出后靠这一行归因「设施起来了没有、点表是哪一份、真装上了哪几个点」
 * （spec §10）。`names` 只列真实装上的点，所以本函数只能在装完之后调 —— 写在前面的
 * `names` 永远是空的。
 * 目录不在这里建：捕获根归 loader 侧解析、建好后经 cfg 传进来（与 agent.c 同一条约定）。 */
static int write_breadcrumb(const tc_config* cfg, tc_pe_id probed, unsigned bound,
                            unsigned installed) {
    char names[256];
    size_t used = 0;
    names[0] = '\0';
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (!g_points[i].installed) continue;
        const char* alias = k_points[i].alias != NULL ? k_points[i].alias : "?";
        int m = snprintf(names + used, sizeof names - used, "%s%s", used == 0 ? "" : ",", alias);
        if (m <= 0 || (size_t)m >= sizeof names - used) return -1;
        used += (size_t)m;
    }
    if (used == 0) {
        names[0] = '-';
        names[1] = '\0';
    }

    char line[640];
    /* `pe=` 的三段就是 tc_pe_id 的字段顺序：SizeOfImage/TimeDateStamp/CheckSum。
       `build_id=`（Steam）只留作信息，不参与校验。 */
    int n = snprintf(line, sizeof line,
                     "facility_start pid=%lu tid=%lu pe=0x%lx/0x%lx/0x%lx build_id=%lu "
                     "points=%u bound=%u installed=%u names=%s\n",
                     (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(),
                     (unsigned long)probed.image_size, (unsigned long)probed.timestamp,
                     (unsigned long)probed.checksum, (unsigned long)k_points_build_id,
                     k_points_count, bound, installed, names);
    if (n <= 0 || (size_t)n >= sizeof line) return -1;

    HANDLE file = CreateFileA(cfg->log_path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return -1;
    DWORD written = 0;
    BOOL ok = WriteFile(file, line, (DWORD)n, &written, NULL);
    /* CloseHandle 成功时不动 GetLastError，但失败时会盖掉 —— 先把要报的那个接住。 */
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok || written != (DWORD)n) {
        SetLastError(err);
        return -1;
    }
    return 0;
}

/* 还没装过任何 detour 的失败：phase 放回 IDLE，loader 修完东西能重试（与 agent_start 失败时清
 * g_running 同一口径）。装过 detour 之后失败的不回退 —— 入口字节已经改过，重试等于在同一处再
 * 改一次。 */
static int start_failed(tc_facility_result reason) {
    InterlockedExchange(&g_phase, TC_PHASE_IDLE);
    return (int)reason;
}

int tc_attach(const char* alias, tc_capability cap, void (*fn)(tc_call*)) {
    if (g_phase == TC_PHASE_IDLE) return 0; /* 点表还没校验/解析，登记不进来 */
    if (alias == NULL || alias[0] == '\0') return 0;
    if (cap != TC_OBSERVE && cap != TC_REPLACE && cap != TC_CALL) return 0;
    /* observe/replace 没有 handler 就是「位置占了没人看」：直接报 2，不留半个生效的点。 */
    if (cap != TC_CALL && fn == NULL) return 2;

    int index = point_index(alias);
    if (index < 0) return 1;
    facility_point* p = &g_points[(unsigned)index];

    /* 入口字节已经改过的点换模式 = 换 detour 形态（call 模式根本不装 detour），那不是运行期能
       做的事（spec §5：能力集合在启动注册期固定）。同一个模式换 handler 可以。 */
    if (p->installed && p->cap != cap) return 0;
    /* 启动完成后新登记一个点也要装 detour，同样是上面那条理由。 */
    if (g_phase == TC_PHASE_READY && !p->bound) return 0;

    p->cap = cap;
    p->handler = fn;
    p->bound = 1;

    if (g_phase == TC_PHASE_READY) {
        /* call 模式的原实现就是函数自己（没有 detour 就没有 trampoline）。 */
        if (p->cap == TC_CALL && p->next == NULL) p->next = p->target;
        /* next 为 NULL 说明这个点没装上（序言不符 / 模块没加载）：不交，状态表里看得见。 */
        if (p->next != NULL && bind_to_dispatch((unsigned)index) != 3) return 0;
    }
    /* 注册期一定还没装 detour（tc_facility_start 里 reg() 在装之前），这里只能说
       "已登记"，不能说"已生效"——否则产品会以为 handler 在跑了。 */
    if (g_phase == TC_PHASE_REGISTERING) return (int)TC_ATTACH_PENDING;
    return (int)TC_ATTACH_LIVE;
}

int tc_point_set_enabled(const char* alias, int enabled) {
    if (alias == NULL || alias[0] == '\0') return 0;
    if (enabled != 0 && enabled != 1) return 0;
    /* 点表还没解析（或在失败后回了 IDLE）：写的位会被 tc_facility_start 的清表冲掉，不假装
       成功。与 tc_attach 在 IDLE 下的口径一致。 */
    if (g_phase == TC_PHASE_IDLE) return 0;

    int index = point_index(alias);
    if (index < 0) return (int)TC_ATTACH_UNKNOWN;
    facility_point* p = &g_points[(unsigned)index];
    p->enabled = enabled ? 1u : 0u;
    /* 已交给 dispatch 的点现在就生效；还没交的（没装上 / 还没到装的那一步）由 bind_to_dispatch
       在交表时按 p->enabled 落地 —— 所以这里不需要区分“先登记后启用”。 */
    if (p->ready && tc_dispatch_set_enabled((unsigned)index, enabled) != 0) return 0;
    return (int)TC_ATTACH_LIVE;
}

void tc_facility_disable_all(void) {
    /* 只翻「产品能停」的点。帧点排除在外：它接的是 pump 的帧来源，停掉它等于把 pump 也停了，
       而 agent.stop 的口径是停观察、不停服务。call 点也没有入口被拦，启用位对它们没有意义
       （见 dispatch.h），所以真正的判据是 installed。上界两个都取，是因为点表比静态表长时
       tc_facility_start 一个点都不装，但 g_points 不能按点表长度去越界。 */
    unsigned count = k_points_count < TC_FACILITY_MAX_POINTS ? k_points_count
                                                            : TC_FACILITY_MAX_POINTS;
    for (unsigned i = 0; i < count; ++i) {
        if (!g_points[i].installed) continue;
        if (k_points[i].kind == TC_POINT_FRAME) continue;
        g_points[i].enabled = 0;
        (void)tc_dispatch_set_enabled(i, 0);
    }
}

int tc_attached(const char* alias) {
    if (alias == NULL || alias[0] == '\0') return 0;
    int index = point_index(alias);
    if (index < 0) return 1;
    const facility_point* p = &g_points[(unsigned)index];
    /* 2 涵盖「没人登记」「登记了但没装上」以及「启动期还没装」三种情况（时序上装永远在注册
       之后，见 tc_facility_start）：产品只需要「不是 3 就是没生效」，具体是哪种看状态表的
       bound / installed 两列。 */
    if (!p->bound || !p->ready) return 2;
    return 3;
}

unsigned tc_point_count(void) { return k_points_count; }

int tc_point_status_at(unsigned index, tc_point_status* out) {
    if (out == NULL) return 1;
    /* 上界用 k_points_count 而不是 TC_FACILITY_MAX_POINTS：点表比静态表长时设施一个点都不装
       （见 tc_facility_start），那些下标也就没有状态可报。 */
    if (index >= k_points_count) return 1;

    const facility_point* p = &g_points[index];
    const tc_point* pt = &k_points[index];
    out->alias = pt->alias;
    out->module = pt->module;
    out->kind = pt->kind;
    /* 「有没有产品注册」看 bound 不够：帧点在 tc_facility_start 里也被置 bound（它抢在
       tc_attach 前面拿同一个别名），但它的 cap/handler 是设施自己给的，不是产品登记。 */
    out->cap = (p->bound && pt->kind != TC_POINT_FRAME) ? (uint8_t)p->cap : (uint8_t)0;
    out->installed = p->installed ? 1u : 0u;
    out->enabled = p->enabled ? 1u : 0u;
    /* 计数在 dispatch 那一路：本文件不自己累加，否则「handler 真跑了」和「这个点被调了」
       会变成两个数，而只有前者能证明 handler 在工作。 */
    out->hits = tc_dispatch_hits(index);
    return 0;
}

/* 一行 log，写进 cfg 给的那个文件（与面包屑同一个文件、同一种追加）。写不出来就算了：这条 log 是
 * 「互斥量没建成」的证据，不是启动的判据。 */
static void append_log_line(const char* log_path, const char* line) {
    HANDLE file = CreateFileA(log_path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    (void)WriteFile(file, line, (DWORD)strlen(line), &written, NULL);
    CloseHandle(file);
}

/* 抢「本进程已经有设施」这个标记。返回 TC_FACILITY_OK = 本实例是唯一的一份；
 * TC_FACILITY_ERR_STARTED = 已经有一个实例在跑，调用方一个点都不要装。
 *
 * CreateMutexA 自己失败（句柄耗尽、受限会话）不算「已有实例」：那是环境问题，把它报成重复注入
 * 等于这类机器上永远起不来 —— 记一行 log 后照常启动。 */
static int claim_instance_mutex(const char* log_path) {
    char name[64];
    int n = snprintf(name, sizeof name, TC_FACILITY_MUTEX_NAME_FMT,
                     (unsigned long)GetCurrentProcessId());
    if (n <= 0 || (size_t)n >= sizeof name) {
        append_log_line(log_path, "facility_start mutex=name_too_long\n");
        return (int)TC_FACILITY_OK;
    }

    HANDLE mutex = CreateMutexA(NULL, FALSE, name);
    /* 紧跟 CreateMutexA 读：GetLastError 是线程级的，中间任何一个 Win32 调用都可能把它盖掉，
       ERROR_ALREADY_EXISTS 一丢，第二个实例就被当成第一个放进来了。 */
    DWORD err = GetLastError();
    if (mutex == NULL) {
        char line[64];
        int m = snprintf(line, sizeof line, "facility_start mutex=create_failed err=%lu\n",
                         (unsigned long)err);
        if (m > 0 && (size_t)m < sizeof line) append_log_line(log_path, line);
        return (int)TC_FACILITY_OK;
    }
    if (err == ERROR_ALREADY_EXISTS) {
        /* 已有实例撑着这个对象，我们这个句柄不该留：关掉不会销毁它。 */
        CloseHandle(mutex);
        return (int)TC_FACILITY_ERR_STARTED;
    }
    g_instance_mutex = mutex;
    return (int)TC_FACILITY_OK;
}

int tc_facility_start(const tc_config* cfg, int (*reg)(void)) {
    if (cfg == NULL || cfg->log_path == NULL || cfg->log_path[0] == '\0') {
        return (int)TC_FACILITY_ERR_ARG;
    }
    if (reg == NULL) return (int)TC_FACILITY_ERR_ARG;
    /* 参数过了才抢标记：参数错是 loader 改一下就能重试的（start_failed 把 phase 放回 IDLE），
       提前占下互斥量会把这个可重试的失败变成「重试也是 STARTED」。 */
    int claimed = claim_instance_mutex(cfg->log_path);
    if (claimed != (int)TC_FACILITY_OK) return claimed;
    if (InterlockedCompareExchange(&g_phase, TC_PHASE_REGISTERING, TC_PHASE_IDLE) != TC_PHASE_IDLE) {
        return (int)TC_FACILITY_ERR_STARTED;
    }
    memset(g_points, 0, sizeof g_points); /* 上一次失败的启动可能留着 bound 位 */

    if (k_points_count > TC_FACILITY_MAX_POINTS) return start_failed(TC_FACILITY_ERR_TABLE);

    /* 1. 构建身份。PE 三元组读不到或与点表不等都算失败：读不到就是「不知道自己是谁」，
       那与「是别的构建」对点表来说是一回事 —— 两种都不装点。 */
    tc_pe_id probed;
    if (read_exe_pe_id(&probed) != 0) return start_failed(TC_FACILITY_ERR_BUILD);
    if (!pe_id_equal(&probed, &k_points_pe_id)) return start_failed(TC_FACILITY_ERR_BUILD);

    /* 2. 解析每个点的实际地址。解析不出来的点留 target = NULL，装那一步会跳过它，其余照常。
       enabled 也在这里落地：g_points 是静态表，零初始化不是“默认开”，而分两步（memset → 逐个
       置 1）才能同时满足“重试启动不继承上次的停用位”和“默认全开”。 */
    for (unsigned i = 0; i < k_points_count; ++i) {
        HMODULE base = module_base(k_points[i].module);
        g_points[i].target = base != NULL
                                 ? (void*)((unsigned char*)base + (uintptr_t)k_points[i].rva)
                                 : NULL;
        g_points[i].enabled = 1;
    }

    /* 3. 产品注册。必须在装 detour 之前：从注册完到装上之间，点位还没被拦，游戏侧看到的是
       完全没改过的函数 —— 反过来（先装）就会有一段「拦了但没人处理」的时间。 */
    if (reg() != 0) return start_failed(TC_FACILITY_ERR_REG);

    /* 4. 注册完，能力集合固定，开始装。 */
    g_phase = TC_PHASE_READY;

    /* 帧点接管 = 设施自己当帧来源，所以停摆基线也归设施：不先记这个起点，首次 tick 之前
       `agent_pump_stalled()` 一律说「没停摆」（pump.c 拿 last_tick == 0 当「从未 tick」），
       而「装了却一帧都没来」正是 §6.3 要看得见的那种。init 无分配、可重复调。 */
    (void)agent_pump_init();

    unsigned bound = 0;
    unsigned installed = 0;
    for (unsigned i = 0; i < k_points_count; ++i) {
        facility_point* p = &g_points[i];
        /* 帧点不等 tc_attach：它没有产品 handler 可等。这一句是注册期（reg()）之后对帧点的
           最后一次写入 —— 产品在 reg() 里碰了同一个别名也抢不走泵。 */
        if (k_points[i].kind == TC_POINT_FRAME) {
            p->cap = TC_OBSERVE; /* 记一笔后照常跑原实现：tick 与返回值都得过去 */
            p->handler = frame_handler;
            p->bound = 1;
        }
        if (!p->bound) continue;
        bound += 1;
        if (p->cap == TC_CALL) {
            /* call 模式不装 detour：外部发起时走同一个 thunk，next 就是函数自己。 */
            if (p->target == NULL) continue;
            p->next = p->target;
            if (bind_to_dispatch(i) != 3) p->next = NULL;
            continue;
        }
        if (install_detour(i)) installed += 1;
    }

    /* 5. 面包屑报的是真实装上的点数，所以只能写在这里。 */
    if (write_breadcrumb(cfg, probed, bound, installed) != 0) {
        /* 留不下痕迹就不该继续拦：把启用位全关（不恢复入口字节，spec §6）。
           现在的注释改于 dispatch 有了 tc_dispatch_set_enabled 之后 ——
           之前这句写的是「不撤」，因为那时没有关断手段。 */
        for (unsigned i = 0; i < k_points_count; ++i) {
            if (!g_points[i].installed) continue;
            g_points[i].enabled = 0;
            (void)tc_dispatch_set_enabled(i, 0);
        }
        return (int)TC_FACILITY_ERR_TRACE;
    }
    return (int)TC_FACILITY_OK;
}
