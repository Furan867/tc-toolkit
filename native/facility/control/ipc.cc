/* 本地命名管道端点：帧编解码 + 控制面命令（协议 v3，spec §11）。
 *
 * 这里不是网络服务：管道名在本机 `\.\pipe\` 下，单实例、单连接；外部 Python 用
 * libs/game_ipc.py 连接。协议头与 Python 的 HEADER 一致：
 *
 *   [4B total_len][1B version][1B op][2B flags][4B request_id][payload]
 *
 * payload 是 UTF-8 JSON。v3 里开关只剩**产品级** active 位：`points.enable`/`points.disable`
 * 按点的 owner 找到产品再翻位，与 `product.enable`/`product.disable` 是同一件事的两种寻址方式，
 * 都不 install、不碰 detour。所以 `status` 的 points[] 带 `owner` 与 `active`（那是 owner 的
 * 启用位，不是点自己的），`products` 列产品表。请求 payload 只有 `call` / `points.*` /
 * `product.*` / `call.poll` / `call.cancel` 解析，其余忽略。
 *
 * 入口两段都在这里（为什么分见 `ipc.hh`）：`ipc_thread_start` 没有管道时直接失败，不自己补建。
 *
 * 安全边界（§13）：管道只在本会话、只给当前用户；连上之后再按 PID/session/SID 认一次身份 ——
 * 管道名里带着 pid、可以猜，「谁能连」不能只靠 DACL。
 * 所有字节读写都做短读/短写循环，不能用一次 ReadFile/WriteFile 的返回值当完整帧。
 */
#include "control/ipc.hh"

#include "agent.h"
#include "invoke/call.hh"
#include "capture/capture.hh"
#include "core/core_point.hh"   /* 点的 owner/state/cap：快照的纯字段来自这里 */
#include "core/core_phase.hh"   /* 相位与 cfg：status 要报 absent / READY */
#include "core/core_product.hh" /* 产品表的纯字段：products 与 owner_active 读它 */
#include "attach/dispatch.hh"     /* TC_OWNER_FACILITY / TC_OWNER_NONE；命中数只有它有 */
#include "facility.h"
#include "facility_wire.h"    /* IPC_VERSION / IPC_OP_* / 帧头偏移：线上契约 */
#include "lifecycle/lifecycle_internal.hh" /* 产品级开关与 verb 分发：只给控制面，产品看不到 */
/* 机制头（`hook.h` / `ring.h` / `forward.h`）保持 C：本步不转它们。C++ TU 里它们的声明必须落在
   `extern "C"` 里，否则链接期按修饰名找 `forward_*` —— 那是 undefined reference，不是类型错。 */
extern "C" {
#include "forward.h"
}
#include "attach/points.h"
#include "invoke/pump.hh"

#include <aclapi.h>
#include <windows.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IPC_PIPE_BUFFER (64u * 1024u)
/* 一次性 body 的上限：status 是最大的那个（点表每条一百多字节 × 封顶 64 条），capture 与
   products 都比它小，三者共用这一块。装不下时不发半截 JSON（客户端连「哪段坏了」都看不出
   来），改发一条明确的错误。 */
#define IPC_BODY_MAX (16u * 1024u)
/* 别名缓冲：生成器写出来的别名是 `sim.parse_state` / `frame.tick` 这种（最长的十几个字节），
   48 留足余量。**唯一拼写处就在这里**，别再从别处借同名常量。装不下的名字在请求解析那一层
   直接算形状不符，不会截断后拿去查表。 */
#define IPC_NAME_MAX 48
/* agent 自身 sha256 的十六进制 + NUL（forward_sha256_hex 的写法）。 */
#define IPC_SHA_MAX 65
#define IPC_CAPTURE_MAX_RECORDS 64u

/* agent 自身 dll 的 sha 只算一次；读的文件大小封顶（forward_sha256_hex 同样按 64 MiB 收）。 */
#define IPC_SHA_FILE_MAX (64ull * 1024ull * 1024ull)
/* FILETIME 从 1601-01-01 起算、单位 100 ns；协议里的 game_start_time 是 Unix 秒。 */
#define IPC_UNIX_EPOCH_TICKS 116444736000000000ull
#define IPC_TICKS_PER_SEC 10000000ull

/* §7 的管道安全位。MinGW-w64 的 <winbase.h> 里有这个常量，这里只是兜住换工具链的情况：
   缺了它管道会接受远端客户端，而「只允许当前用户、当前会话」是这个端点的前提。 */
#ifndef PIPE_REJECT_REMOTE_CLIENTS
#define PIPE_REJECT_REMOTE_CLIENTS 0x00000008u
#endif

static HANDLE g_thread = NULL;
static HANDLE g_pipe = NULL;

/* 安全边界（§7）：建管道时算一次。`g_owner_sid` 是 token 里那个 SID 的**副本** —— token 里的
   那块内存活到 CloseHandle 为止，而 DACL 与每个连上来的客户端都要反复用同一个 SID。 */
static PSID g_owner_sid = NULL;
static DWORD g_session = 0;
static int g_session_known = 0;

/* agent 自身身份（§9「status 回带 agent 自身文件 sha 和构建时间，供 stale 判定」）：
   进程活着期间 dll 不会变，所以只算一次 —— 每帧读一遍文件是拿 IPC 请求去换 I/O。 */
static char g_agent_sha[IPC_SHA_MAX];
static unsigned long long g_agent_build_time = 0;
static unsigned long long g_game_start_time = 0;
static int g_identity_ready = 0;

static int read_exact(HANDLE pipe, void* out, DWORD count) {
    unsigned char* p = (unsigned char*)out;
    DWORD got = 0;
    while (got < count) {
        DWORD n = 0;
        if (!ReadFile(pipe, p + got, count - got, &n, NULL)) return 0;
        if (n == 0) return 0;
        got += n;
    }
    return 1;
}

static int write_exact(HANDLE pipe, const void* data, DWORD count) {
    const unsigned char* p = (const unsigned char*)data;
    DWORD written = 0;
    while (written < count) {
        DWORD n = 0;
        if (!WriteFile(pipe, p + written, count - written, &n, NULL)) return 0;
        if (n == 0) return 0;
        written += n;
    }
    return 1;
}

static void put_u16(unsigned char* p, uint16_t v) {
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
}

static void put_u32(unsigned char* p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static uint16_t get_u16(const unsigned char* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------ §7：管道安全

边界是「当前用户、当前会话」：DACL 写身份，客户端校验再拿进程认一次 —— 管道名里带 pid、
可以猜，所以 DACL 不是唯一的门。 */
static int capture_owner_sid(void) {
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    DWORD need = 0;
    int ok = 0;
    if (!GetTokenInformation(token, TokenUser, NULL, 0, &need) && need != 0) {
        TOKEN_USER* user = (TOKEN_USER*)LocalAlloc(LPTR, need);
        if (user != NULL) {
            if (GetTokenInformation(token, TokenUser, user, need, &need)) {
                DWORD len = GetLengthSid(user->User.Sid);
                g_owner_sid = LocalAlloc(LPTR, len);
                if (g_owner_sid != NULL && CopySid(len, g_owner_sid, user->User.Sid)) {
                    ok = 1;
                } else {
                    if (g_owner_sid != NULL) LocalFree(g_owner_sid);
                    g_owner_sid = NULL;
                }
            }
            LocalFree(user);
        }
    }
    CloseHandle(token);
    return ok;
}

/* 只给当前用户 SID 的显式 DACL。为什么不传 NULL：NULL 的安全描述符不是「谁都连不上」，而是
   让内核套用 token 的默认安全描述符 —— 里面有什么由 token、组策略、继承决定。这个端点的前提是
   「只允许当前用户」，那就得自己写下来。建不出来就返回 0，由调用方拒绝起管道：说不清内容的
   安全描述符不能当成安全。 */
static int build_pipe_security(SECURITY_ATTRIBUTES* sa, SECURITY_DESCRIPTOR* sd, PACL* acl) {
    if (g_owner_sid == NULL) return 0;
    EXPLICIT_ACCESS_A access;
    memset(&access, 0, sizeof access);
    access.grfAccessPermissions = GENERIC_READ | GENERIC_WRITE;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = (LPSTR)g_owner_sid;
    *acl = NULL;
    if (SetEntriesInAclA(1, &access, NULL, acl) != ERROR_SUCCESS) return 0;
    if (!InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(sd, TRUE, *acl, FALSE)) {
        LocalFree(*acl);
        *acl = NULL;
        return 0;
    }
    sa->nLength = (DWORD)sizeof *sa;
    sa->lpSecurityDescriptor = sd;
    sa->bInheritHandle = FALSE;
    return 1;
}

/* 连上来的客户端是谁（§7「服务端校验客户端 PID/SID/session」）。

   剩下什么缺口，写清楚，别把「当前用户、当前会话」当成「某一个进程」：
   - 同一用户、同一会话里的**任何**进程都能连进来（v1 单 owner，没有每客户端令牌/挑战）；
   - 管道名里带 pid，可猜，也能被抢先建 —— 那一侧的对手由客户端用
     `SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION` 校验服务端（Python 侧，不在本层）；
   - 不比对完整性级别：同用户的高完整性进程连低完整性 agent 也放行。agent 只读游戏状态、
     只做表内调用，v1 不为它加完整性墙。 */
static int client_allowed(HANDLE pipe) {
    if (!g_session_known || g_owner_sid == NULL) return 0; /* 认不出自己就不放行任何人 */
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || pid == 0) return 0;
    DWORD session = 0;
    if (!ProcessIdToSessionId((DWORD)pid, &session) || session != g_session) return 0;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (process == NULL) return 0;
    int ok = 0;
    HANDLE token = NULL;
    if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
        DWORD need = 0;
        if (!GetTokenInformation(token, TokenUser, NULL, 0, &need) && need != 0) {
            TOKEN_USER* user = (TOKEN_USER*)LocalAlloc(LPTR, need);
            if (user != NULL) {
                if (GetTokenInformation(token, TokenUser, user, need, &need)) {
                    ok = EqualSid(user->User.Sid, g_owner_sid) != 0;
                }
                LocalFree(user);
            }
        }
        CloseHandle(token);
    }
    CloseHandle(process);
    return ok;
}

/* ------------------------------------------------------------ 自身身份（sha / 构建时间）

§7 的 hello 与 §9 的 status 都要 agent 自身文件的 sha 与构建时间：客户端拿它们判断进程里跑的
是不是盘上那一份（stale_agent）。 */
static int agent_module(HMODULE* out) {
    /* 本文件拿不到 HINSTANCE（agent.c 只留给自己），所以按「本文件一个静态对象的地址」取模块：
       GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 认的是模块内任意地址，数据也算。 */
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              (LPCWSTR)(const void*)&g_identity_ready, out) != 0 &&
           *out != NULL;
}

/* 读自身文件的全部字节。为什么整块读而不是流式喂哈希：现成的 sha 实现在 forward 层
   （`forward_sha256_hex`），它收一整块缓冲；dll 体积有界（IPC_SHA_FILE_MAX 封顶），为流式
   再写第二份 CNG 绑定就是同一件事的两份代码。 */
static int read_agent_file(unsigned char** out, long long* size) {
    *out = NULL;
    *size = 0;
    HMODULE module = NULL;
    if (!agent_module(&module)) return 0;

    /* MAX_PATH 的两倍：GetModuleFileNameW 路径过长时返回容量、不报错。 */
    wchar_t path[2 * MAX_PATH];
    DWORD len = GetModuleFileNameW(module, path, (DWORD)(sizeof path / sizeof path[0]));
    if (len == 0 || len >= sizeof path / sizeof path[0]) return 0;

    /* 共享读/写/删：游戏正跑着，这个文件可能已被别人打开。 */
    HANDLE file = CreateFileW(path, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER file_size;
    file_size.QuadPart = 0;
    unsigned char* buf = NULL;
    LONGLONG want = 0;
    if (GetFileSizeEx(file, &file_size) && file_size.QuadPart > 0 &&
        (unsigned long long)file_size.QuadPart <= IPC_SHA_FILE_MAX) {
        want = file_size.QuadPart;
        buf = (unsigned char*)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)want);
    }
    int ok = 0;
    if (buf != NULL) {
        DWORD got = 0;
        ok = 1;
        while ((LONGLONG)got < want) {
            DWORD n = 0;
            if (!ReadFile(file, buf + got, (DWORD)(want - (LONGLONG)got), &n, NULL) || n == 0) {
                ok = 0;
                break;
            }
            got += n;
        }
    }
    CloseHandle(file);
    if (!ok) {
        if (buf != NULL) HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }
    *out = buf;
    *size = want;
    return 1;
}

/* 自身 PE 头的 TimeDateStamp：链接时写死，单位秒，与协议里的 agent_build_time 同形。 */
static unsigned long long module_build_time(void) {
    HMODULE module = NULL;
    if (!agent_module(&module)) return 0;
    const unsigned char* base = (const unsigned char*)(const void*)module;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)(const void*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS* nt =
        (const IMAGE_NT_HEADERS*)(const void*)(base + (size_t)dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return (unsigned long long)nt->FileHeader.TimeDateStamp;
}

static void capture_agent_identity(void) {
    if (g_identity_ready) return;
    g_identity_ready = 1; /* 算不出来也置位：不拿一次失败换每帧一次读盘 */
    g_agent_build_time = module_build_time();
    unsigned char* bytes = NULL;
    long long size = 0;
    if (read_agent_file(&bytes, &size)) {
        char hex[IPC_SHA_MAX];
        hex[0] = '\0';
        forward_sha256_hex(bytes, size, hex); /* 失败时不动 hex */
        HeapFree(GetProcessHeap(), 0, bytes);
        if (strlen(hex) == IPC_SHA_MAX - 1) memcpy(g_agent_sha, hex, sizeof hex);
    }
}

/* 本进程的启动时间（Unix 秒）：只问内核要一次进程创建时间。 */
static unsigned long long process_start_time(void) {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    ULARGE_INTEGER ticks;
    ticks.LowPart = created.dwLowDateTime;
    ticks.HighPart = created.dwHighDateTime;
    if (ticks.QuadPart < IPC_UNIX_EPOCH_TICKS) return 0;
    return (ticks.QuadPart - IPC_UNIX_EPOCH_TICKS) / IPC_TICKS_PER_SEC;
}

static int send_body(HANDLE pipe, unsigned char op, unsigned char flags, uint32_t request_id,
                     const char* body) {
    size_t body_len = body == NULL ? 0 : strlen(body);
    size_t total = IPC_HEADER_SIZE + body_len;
    if (total > IPC_MAX_FRAME) return 0;

    unsigned char header[IPC_HEADER_SIZE];
    put_u32(header + TC_WIRE_HDR_TOTAL, (uint32_t)total);
    header[TC_WIRE_HDR_VERSION] = IPC_VERSION;
    header[TC_WIRE_HDR_OP] = op;
    put_u16(header + TC_WIRE_HDR_FLAGS, flags);
    put_u32(header + TC_WIRE_HDR_REQUEST_ID, request_id);
    if (!write_exact(pipe, header, (DWORD)sizeof header)) return 0;
    if (body_len != 0 && !write_exact(pipe, body, (DWORD)body_len)) return 0;
    return 1;
}

/* ---------------------------------------------------------------- status 的 JSON

用定长缓冲逐段追加，而不是一个 snprintf 写完：target 是运行时数量，写死了格式串就得先知
道总长；而缓冲不够时必须能被发现（半截 JSON 比错误码更难查）。保留字节按构造算：见下面
每个格式化函数自己的上限。 */
typedef struct {
    char* buf;
    size_t cap;
    size_t len;
    int overflow;
} json_buf;

static void json_raw(json_buf* out, const char* text) {
    size_t len = strlen(text);
    if (out->overflow) return;
    if (out->len + len + 1 > out->cap) {
        out->overflow = 1;
        return;
    }
    memcpy(out->buf + out->len, text, len);
    out->len += len;
    out->buf[out->len] = '\0';
}

/* 字符串按 JSON 规则转义：名字来自画像文件，agent 不假定它们是 ASCII —— 一个没转义的引号
就足以把整帧 status 拆坏。 */
static void json_string(json_buf* out, const char* text) {
    json_raw(out, "\"");
    for (const unsigned char* p = (const unsigned char*)text; *p != '\0'; ++p) {
        if (*p == '"' || *p == '\\') {
            char escaped[3] = {'\\', (char)*p, '\0'};
            json_raw(out, escaped);
        } else if (*p < 0x20) {
            char escaped[8];
            snprintf(escaped, sizeof escaped, "\\u%04x", (unsigned)*p);
            json_raw(out, escaped);
        } else {
            char one[2] = {(char)*p, '\0'};
            json_raw(out, one);
        }
    }
    json_raw(out, "\"");
}

static void json_uint(json_buf* out, unsigned long long value) {
    char text[24]; /* 20 位是 uint64 的十进制上限 */
    size_t used = sizeof text - 1;
    text[used] = '\0';
    do {
        text[--used] = (char)('0' + (int)(value % 10));
        value /= 10;
    } while (value != 0);
    json_raw(out, text + used);
}

/* owner 是 -1 / -2（TC_OWNER_*），json_uint 印不了负数。 */
static void json_int(json_buf* out, long long value) {
    if (value >= 0) {
        json_uint(out, (unsigned long long)value);
        return;
    }
    json_raw(out, "-");
    /* 先加一、取反、再加一：LLONG_MIN 直接取反是溢出 */
    json_uint(out, (unsigned long long)(-(value + 1)) + 1ull);
}

/* 点表的静态身份里 status 要发的一部分：module 枚举 → 协议里的拼写。 */
static const char* module_name(uint8_t module) {
    switch (module) {
    case TC_MOD_EXE: return "exe";
    case TC_MOD_GAME_ENGINE: return "game_engine";
    case TC_MOD_COMPILE: return "compile";
    default: return "unknown"; /* 枚举之外的值：生成器写错才会出现，报出来比藏起来好 */
    }
}

/* 0 = 点表里有这个点但没产品注册（帧点也走这一条：它由设施自己接，不是产品登记）。 */
static const char* cap_name(uint8_t cap) {
    switch (cap) {
    case TC_OBSERVE: return "observe";
    case TC_REPLACE: return "replace";
    case TC_CALL: return "call";
    default: return "none";
    }
}

/* 谁接这个点（points.h 的 tc_point_kind）。与 cap 分开报：帧点的 cap 恒为 none，
   只看 cap 分不清「设施自己的点」和「产品没登记的点」。 */
static const char* kind_name(uint8_t kind) {
    switch (kind) {
    case TC_POINT_FRAME: return "frame";
    case TC_POINT_USER: return "user";
    default: return "unknown"; /* 枚举之外的值：生成器写错才会出现 */
    }
}

/* 产品状态（§11 的 products）：拼写是跨语言契约，与 Python 侧一字不差。 */
static const char* product_state_name(tc_product_state state) {
    switch (state) {
    case TC_PRODUCT_STARTING: return "starting";
    case TC_PRODUCT_RUNNING: return "running";
    case TC_PRODUCT_DISABLED: return "disabled";
    default: return "unknown"; /* 枚举之外的值：设施写错才会出现 */
    }
}

/* 别名 → 点表下标。设施只按 index 报快照，没有按名字查的接口；点表是编译期常量（静态表封顶
   64 条），逐条比别名比再加一份映射表便宜，也少一处会过期的副本。
   不存在回 -1 —— `call` 与运行期开关都靠它把「表外的名字」拦在设施之前。 */
static int point_index_of(const char* alias) {
    for (unsigned i = 0; i < k_points_count; ++i) {
        if (k_points[i].alias != NULL && strcmp(k_points[i].alias, alias) == 0) return (int)i;
    }
    return -1;
}

/* 两个快照形状只在这里定义：生产者是下面这两个拼装函数，消费者是本文件里的 json 输出。
   它们曾经在 `facility_internal.h` 里 —— 那份头把 attach / 调用层 / 快照三件事混在一处，
   于是「谁要一个字段」就把整份跨层面拖了进来，两个循环依赖由此而来。 */
typedef struct {
    const char*    alias;
    int            owner; /* 产品索引 / TC_OWNER_FACILITY / TC_OWNER_NONE */
    tc_point_state state;
    tc_capability  cap;
    uint64_t       hits; /* 来自 attach（`tc_dispatch_hits`），core 不知道这个数 */
} tc_point_info;

typedef struct {
    const char*      name;
    unsigned         needs;
    tc_product_state state;
    int              active;       /* 产品级启用位，0/1 */
    unsigned         points_owned; /* claim 的点数 */
    unsigned         points_live;  /* 其中真装上的 */
    unsigned         points_failed;
} tc_product_info;

/* 一个点的设施快照。设施还没登记这张表时给一份「没绑、没装」的零值而不报错：status 要能列出
   整张静态点表，而不是在设施起来之前回一个空数组。
   拼摆在控制面：字段分居两处 —— core 有 owner/state/cap，命中数在 attach（`tc_dispatch_hits`）。
   任何一边单独给整条快照都得依赖另一边，那正是原来两个环的形状。 */
static void point_snapshot(unsigned index, tc_point_info* out) {
    memset(out, 0, sizeof *out);
    out->owner = TC_OWNER_NONE;
    if (index >= k_points_count) return;
    out->alias = k_points[index].alias;
    out->owner = tc_core_point_owner(index);
    out->state = tc_core_point_state(index);
    out->cap = tc_core_point_cap(index);
    out->hits = tc_dispatch_hits(index);
}

/* 一个产品的设施快照。同一个拼法：字段全在 core，计数由生命周期算完写进去，这里只取。 */
static void product_snapshot(unsigned index, tc_product_info* out) {
    memset(out, 0, sizeof *out);
    out->name = tc_core_product_name(index);
    out->needs = tc_core_product_needs(index);
    out->state = tc_core_product_state(index);
    out->active = tc_core_product_active(index);
    out->points_owned = tc_core_product_points_owned(index);
    out->points_live = tc_core_product_points_live(index);
    out->points_failed = tc_core_product_points_failed(index);
}

/* 点现在会不会被调用：v3 的开关在产品上，所以从 owner 取。设施自己的点恒开（跟着主循环），
   没绑的点恒关。 */
static int owner_active(int owner) {
    if (owner == TC_OWNER_FACILITY) return 1;
    if (owner < 0) return 0;
    return tc_core_product_active((unsigned)owner);
}

/* 整张点表的状态（§9 的三层里 agent 能看见的那部分）：
 *   absent  — 设施还没到 READY（启动第 13 步）：逐点报也说不清是「没登记」还是「还没轮到」。
 *   partial — 有点登记了 observe/replace 却没装上（序言不符 / 模块没加载）：handler 不会被调，
 *             而它看着像在工作。call 点按定义不装 detour，不算没装上。
 *   loaded  — 其余：装上的装上了，没注册的本来就不需要装。
 */
static const char* points_state(void) {
    if (!tc_core_is_ready()) return "absent";
    for (unsigned i = 0; i < k_points_count; ++i) {
        tc_point_info point;
        point_snapshot(i, &point);
        if ((point.cap == TC_OBSERVE || point.cap == TC_REPLACE) &&
            point.state != TC_STATE_LIVE) {
            return "partial";
        }
    }
    return "loaded";
}

/* agent 自身文件 sha 与构建时间（§9）：status 与 hello 都带（hello 的字段顺序见 §7）。
   算不出来时报 null，而不是编一个看上去有效的 sha —— 那会让 stale 判定永远错。 */
static void json_agent_identity(json_buf* out) {
    json_raw(out, ",\"agent_sha\":");
    if (g_agent_sha[0] != '\0') json_string(out, g_agent_sha);
    else json_raw(out, "null");
    json_raw(out, ",\"agent_build_time\":");
    json_uint(out, g_agent_build_time);
}

/* 逐点的一条：别名/模块/kind/rva 来自静态点表，owner/装上没有/命中数来自设施快照。
   `active` 是**那个 owner 的**启用位，不是点自己的 —— v3 没有点级开关，叫 enabled 会让读的
   人以为还能逐点开关。字段名与 Python 的 PointStatus 逐条对应。 */
static void json_point(json_buf* out, unsigned index, const tc_point_info* point) {
    json_raw(out, "{\"alias\":");
    json_string(out, point->alias != NULL ? point->alias : k_points[index].alias);
    json_raw(out, ",\"module\":");
    json_string(out, module_name(k_points[index].module));
    json_raw(out, ",\"kind\":");
    json_string(out, kind_name(k_points[index].kind));
    json_raw(out, ",\"cap\":");
    json_string(out, cap_name((uint8_t)point->cap));
    json_raw(out, ",\"installed\":");
    json_raw(out, point->state == TC_STATE_LIVE ? "true" : "false");
    json_raw(out, ",\"active\":");
    json_raw(out, owner_active(point->owner) ? "true" : "false");
    json_raw(out, ",\"hits\":");
    json_uint(out, point->hits);
    json_raw(out, ",\"rva\":");
    json_uint(out, k_points[index].rva);
    json_raw(out, ",\"owner\":");
    json_int(out, point->owner);
    json_raw(out, "}");
}

/* status：进程 state + 点表 + capture 水位 + pump（§9）。
 *
 * 点表就是名单：agent 不再有一份「本该有哪几条」的独立名单，所以报的是「点表里每一条现在什么
 * 状态」，而不是「画像有、这次缺了哪条」。缺一条只能在生成点表时发现。 */
static void build_status_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';

    json_buf body = {out, cap, 0, 0};

    json_raw(&body, "{\"ok\":true,\"pid\":");
    json_uint(&body, (unsigned long long)GetCurrentProcessId());
    json_raw(&body, ",\"state\":");
    json_string(&body, points_state());
    json_raw(&body, ",\"protocol_version\":");
    json_uint(&body, IPC_VERSION);
    json_agent_identity(&body);
    /* 点表生成时记下的 game_build_id：调用方拿它与盘上那份点表对一下，就知道这条 status 的
       rva 是不是同一份构建里的地址。 */
    json_raw(&body, ",\"build_id\":");
    json_uint(&body, k_points_build_id);
    json_raw(&body, ",\"points\":[");
    for (unsigned i = 0; i < k_points_count; ++i) {
        tc_point_info point;
        point_snapshot(i, &point);
        if (i != 0) json_raw(&body, ",");
        json_point(&body, i, &point);
    }
    json_raw(&body, "],\"capture\":{\"first_seq\":");
    uint64_t first_seq = 0, last = 0, dropped = 0, truncated = 0;
    agent_capture_stats(&first_seq, &last, &dropped, &truncated);
    json_uint(&body, first_seq);
    json_raw(&body, ",\"last_seq\":");
    json_uint(&body, last);
    json_raw(&body, ",\"dropped\":");
    json_uint(&body, dropped);
    json_raw(&body, ",\"truncated\":");
    json_uint(&body, truncated);
    json_raw(&body, "}");
    /* pump 停摆（§6.3 / §9）：ticks 与 stalled 都要报 —— 调用方据它区分「pump 没装」与
       「pump 装了但不走」，不必自己拿 ticks 算阈值（阈值只在 pump.cc 一处定义）。 */
    json_raw(&body, ",\"pump\":{\"ticks\":");
    json_uint(&body, agent_pump_ticks());
    json_raw(&body, ",\"stalled\":");
    json_raw(&body, agent_pump_stalled() ? "true" : "false");
    json_raw(&body, "}}");

    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"status_overflow\"}";
        if (sizeof kFallback <= cap) memcpy(out, kFallback, sizeof kFallback);
        else out[0] = '\0';
    }
}

/* products（§11）：产品表快照。产品数很小（一个 dll 就几个），与 status 共用一块 body 缓冲。 */
static void build_products_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';
    json_buf body = {out, cap, 0, 0};
    json_raw(&body, "{\"ok\":true,\"products\":[");
    unsigned count = tc_core_product_count();
    int first = 1;
    for (unsigned i = 0; i < count; ++i) {
        tc_product_info product;
        product_snapshot(i, &product);
        if (!first) json_raw(&body, ",");
        first = 0;
        json_raw(&body, "{\"name\":");
        json_string(&body, product.name != NULL ? product.name : "");
        json_raw(&body, ",\"state\":");
        json_string(&body, product_state_name(product.state));
        json_raw(&body, ",\"active\":");
        json_raw(&body, product.active != 0 ? "true" : "false");
        json_raw(&body, ",\"points_owned\":");
        json_uint(&body, product.points_owned);
        json_raw(&body, ",\"points_live\":");
        json_uint(&body, product.points_live);
        json_raw(&body, ",\"points_failed\":");
        json_uint(&body, product.points_failed);
        json_raw(&body, ",\"needs\":");
        json_uint(&body, product.needs);
        json_raw(&body, "}");
    }
    json_raw(&body, "]}");
    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"products_overflow\"}";
        if (sizeof kFallback <= cap) memcpy(out, kFallback, sizeof kFallback);
        else out[0] = '\0';
    }
}

/* hello（§11）：字段名就是协议 —— 加/改任一字段都要升 protocol_version。帧头版本不匹配由
   serve_one 先拦；这里的 protocol_version 是让对端必要时再核一次。 */
static void build_hello_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';
    json_buf body = {out, cap, 0, 0};

    json_raw(&body, "{\"ok\":true,\"protocol_version\":");
    json_uint(&body, IPC_VERSION);
    json_raw(&body, ",\"max_frame\":");
    json_uint(&body, IPC_MAX_FRAME);
    json_agent_identity(&body);
    json_raw(&body, ",\"game_pid\":");
    json_uint(&body, (unsigned long long)GetCurrentProcessId());
    json_raw(&body, ",\"game_start_time\":");
    json_uint(&body, g_game_start_time);
    json_raw(&body, ",\"state\":");
    json_string(&body, points_state());
    json_raw(&body, "}");

    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"hello_overflow\"}";
        if (sizeof kFallback <= cap) memcpy(out, kFallback, sizeof kFallback);
        else out[0] = '\0';
    }
}

/* capture.read：只读环，不消费、也不落盘（§10 说落盘只在 capture.flush 与进程退出）。 */
static void build_capture_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = 0;
    json_buf body = {out, cap, 0, 0};
    agent_capture_entry entries[IPC_CAPTURE_MAX_RECORDS];
    size_t count = agent_capture_read(entries, IPC_CAPTURE_MAX_RECORDS);
    uint64_t first = 0, last = 0, dropped = 0, truncated = 0;
    agent_capture_stats(&first, &last, &dropped, &truncated);

    json_raw(&body, "{\"ok\":true,\"first_seq\":");
    json_uint(&body, first);
    json_raw(&body, ",\"last_seq\":");
    json_uint(&body, last);
    json_raw(&body, ",\"dropped\":");
    json_uint(&body, dropped);
    json_raw(&body, ",\"truncated\":");
    json_uint(&body, truncated);
    json_raw(&body, ",\"records\":[");
    for (size_t i = 0; i < count; ++i) {
        if (i != 0) json_raw(&body, ",");
        json_raw(&body, "{\"seq\":");
        json_uint(&body, (unsigned long long)(first + i));
        json_raw(&body, ",\"qpc\":");
        json_uint(&body, (unsigned long long)entries[i].qpc);
        json_raw(&body, ",\"tid\":");
        json_uint(&body, entries[i].tid);
        json_raw(&body, ",\"target_index\":");
        json_uint(&body, entries[i].target_index);
        json_raw(&body, "}");
    }
    json_raw(&body, "]}");
    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"capture_overflow\"}";
        if (sizeof kFallback <= cap) memcpy(out, kFallback, sizeof kFallback);
        else out[0] = 0;
    }
}


/* call 的请求体是 JSON；这里只找几个固定键，不引入 JSON 库。返回 key 后的冒号位置。 */
static const char* find_key(const char* json, const char* key) {
    char pattern[64];
    int n = snprintf(pattern, sizeof pattern, "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof pattern) return NULL;
    const char* p = strstr(json, pattern);
    if (p == NULL) return NULL;
    p = strchr(p + n, ':');
    return p == NULL ? NULL : p + 1;
}

static const char* skip_json_space(const char* p) {
    while (p != NULL && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
    return p;
}

static int find_json_string(const char* json, const char* key, char* out, size_t cap) {
    const char* p = skip_json_space(find_key(json, key));
    if (p == NULL || *p != '"') return 0;
    ++p;
    size_t used = 0;
    while (*p != '\0' && *p != '"') {
        if (used + 1 >= cap) return 0;
        out[used++] = *p++;
    }
    if (*p != '"') return 0;
    out[used] = '\0';
    return 1;
}

static int find_json_long(const char* json, const char* key, long long* out) {
    const char* p = skip_json_space(find_key(json, key));
    if (p == NULL) return 0;
    char* end = NULL;
    long long value = strtoll(p, &end, 10);
    if (end == p) return 0;
    *out = value;
    return 1;
}

/* `"args":[…]` → 整数表，返回元素个数（最多 cap 个）；没这个键 / 不是数组 / 元素不是整数 /
   比 cap 长，都回 -1（形状不符）。**这里不截断也不补齐**：实参个数由调用方和点的签名对，
   多给的由 call.cc 按签名 argc 拒（bad_alias），少了的那几槽也由它按 0 填 —— 在这一层动手
   就是把「参数给错了」变成「那个参数是 0」，而 tc_call_set_int 越界是静默忽略。 */
static int find_json_args(const char* json, uint64_t* out, unsigned cap) {
    const char* p = find_key(json, "args");
    if (p == NULL) return -1;
    p = strchr(p, '[');
    if (p == NULL) return -1;
    ++p;
    unsigned used = 0;
    for (;;) {
        p = skip_json_space(p);
        if (*p == ']') return (int)used;   /* 空表 = 0 个，不是错 */
        if (used >= cap) return -1;
        /* 槽是 uint64_t，所以按无符号解析：strtoll 遇到 0x8000000000000000 这类值会 ERANGE
           回 LLONG_MAX，真机表现为 rol(0x8000000000000000,1) 回 0xFFFFFFFFFFFFFFFE。
           strtoull 对前导 '-' 取负（模 2^64），-1 因此落到 0xFFFFFFFFFFFFFFFF —— 正是哨兵
           要的值；真超出 uint64 范围回 ERANGE，按形状不符拒，不静默饱和。 */
        char* end = NULL;
        errno = 0;
        unsigned long long value = strtoull(p, &end, 10);
        if (end == p || errno == ERANGE) return -1;
        out[used++] = (uint64_t)value;
        p = skip_json_space(end);
        if (*p == ',') { ++p; continue; }
        if (*p == ']') return (int)used;
        return -1;
    }
}

/* `tc_facility_product_set_active` 的返回值 → 协议里的错误码（§11）。名字只有三个：
   phase = 设施还没到 READY；busy = 上次 disable 的拆除还没跑完（这时 enable 会把刚启的拆掉）；
   arg = 没这个产品或 active 不是 0/1。不在这一档里的码也报 arg —— 把设施的内部码原样扔给
   客户端，它连这个码是好是坏都分不出。 */
static void write_active_reply(int rc, int active, char* out, size_t cap) {
    if (rc == TC_ERR_NONE) {
        snprintf(out, cap, "{\"ok\":true,\"active\":%s}", active ? "true" : "false");
        return;
    }
    const char* error = "arg";
    if (rc == TC_ERR_PHASE) error = "phase";
    else if (rc == TC_ERR_BUSY) error = "busy";
    snprintf(out, cap, "{\"ok\":false,\"error\":\"%s\"}", error);
}

/* points.enable / points.disable：按点的 owner 找到产品，翻那个产品级的 active 位。v3 没有点级
   开关，也不 install、不碰 detour（§11）。 */
static void point_set_active(const char* payload, int active, char* out, size_t cap) {
    char alias[IPC_NAME_MAX];
    if (!find_json_string(payload, "alias", alias, sizeof alias)) {
        /* 没给、不是字符串、或者太长：都是请求形状不符，不是「表外的名字」。 */
        snprintf(out, cap, "{\"ok\":false,\"error\":\"bad_args\"}");
        return;
    }
    int index = point_index_of(alias);
    if (index < 0) {
        snprintf(out, cap, "{\"ok\":false,\"error\":\"unknown_alias\"}");
        return;
    }
    tc_point_info point;
    point_snapshot((unsigned)index, &point);
    /* 设施自己的点跟着主循环走，没绑的点没有 owner：两个都不是能翻的对象。 */
    if (point.owner < 0) {
        snprintf(out, cap, "{\"ok\":false,\"error\":\"arg\"}");
        return;
    }
    const char* name = tc_core_product_name((unsigned)point.owner);
    if (name == NULL) {
        snprintf(out, cap, "{\"ok\":false,\"error\":\"arg\"}");
        return;
    }
    write_active_reply(tc_facility_product_set_active(name, active), active, out, cap);
}

/* product.enable / product.disable：按名字翻 active 位（§11）。enable 的前提是该产品的 `stop`
   已经跑完，没跑完由设施回 TC_ERR_BUSY —— 这里只转述。 */
static void product_set_active(const char* payload, int active, char* out, size_t cap) {
    char name[IPC_NAME_MAX];
    if (!find_json_string(payload, "name", name, sizeof name)) {
        snprintf(out, cap, "{\"ok\":false,\"error\":\"bad_args\"}");
        return;
    }
    /* 先按名字查一次：没这个产品是请求写错了，与设施当前在哪一步无关，不该报成 phase。 */
    if (tc_core_product_find(name) < 0) {
        snprintf(out, cap, "{\"ok\":false,\"error\":\"arg\"}");
        return;
    }
    write_active_reply(tc_facility_product_set_active(name, active), active, out, cap);
}

/* 一次连接内的请求循环。未知 op 回错误 JSON，不崩。 */
static int serve_one(HANDLE pipe) {
    /* 一次性 body 缓冲：status / hello / products / capture.read 各自独占一个分支，共用这一块，
       不占全局也不每次堆分配。 */
    char body_buf[IPC_BODY_MAX];
    char error_body[192];

    for (;;) {
        unsigned char header[IPC_HEADER_SIZE];
        if (!read_exact(pipe, header, (DWORD)sizeof header)) return 0;
        uint32_t total = get_u32(header + TC_WIRE_HDR_TOTAL);
        unsigned char version = header[TC_WIRE_HDR_VERSION];
        unsigned char op = header[TC_WIRE_HDR_OP];
        uint16_t flags = get_u16(header + TC_WIRE_HDR_FLAGS);
        uint32_t request_id = get_u32(header + TC_WIRE_HDR_REQUEST_ID);
        if (total < IPC_HEADER_SIZE || total > IPC_MAX_FRAME) return 0; /* 长度不一致直接断连（§13） */
        if (version != IPC_VERSION) {
            /* 版本不兼容**不是断连**（§11）：先说清 expected/got，再关；否则对端只看到「连不上」，
               分不出「agent 版本不对」与「没起来」。*/
            snprintf(error_body, sizeof error_body,
                     "{\"status\":\"error\",\"error\":\"protocol_mismatch\","
                     "\"payload\":{\"expected\":%u,\"got\":%u}}",
                     (unsigned)IPC_VERSION, (unsigned)version);
            (void)send_body(pipe, op, flags, request_id, error_body);
            return 0;
        }

        uint32_t payload_len = total - IPC_HEADER_SIZE;
        /* call 要读 target 与 args；其余 op 只丢弃 payload。上限按 4 KiB 处理，
           超过就直接断连（协议有 max_frame，正常客户端不会发巨型 call）。 */
        unsigned char payload[4096];
        if (payload_len >= sizeof payload) return 0;
        if (payload_len != 0 && !read_exact(pipe, payload, payload_len)) return 0;
        payload[payload_len] = 0;

        char small[256];
        const char* body = small;
        if (op == IPC_OP_CALL) {
            char target[IPC_NAME_MAX];
            /* 实参表按点表上限（tc_capacity.h 的 TC_MAX_ARGS）开在栈上：个数由请求决定，
               nargs 如实往下传，这里不改长度。 */
            uint64_t args[TC_MAX_ARGS];
            int nargs = find_json_args((char*)payload, args, TC_MAX_ARGS);
            int have_target = find_json_string((char*)payload, "target", target,
                                               sizeof target);
            int index = have_target ? point_index_of(target) : -1;
            /* 给了 `target` 但不是（装得下的）字符串：那是请求形状不符，不是「表外的名字」。 */
            int target_malformed = !have_target && find_key((char*)payload, "target") != NULL;
            if (target_malformed) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"bad_args\"}");
            } else if (!have_target || index < 0) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"unsupported_target\"}");
            } else if (nargs < 0) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"bad_args\"}");
            } else if (strstr((char*)payload, "\"async\":true") != NULL) {
                /* 异步调用通道随 call.cc 重写被移除（现在是单飞同步调用，没有可 poll 的对象），
                   需要时再设计。op 码与响应字段都留着，只把结果降级成「不支持」—— 客户端
                   因此分得清「这一版没有异步」与「不认识的 op」。 */
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\",\"call_id\":%u,"
                         "\"error\":\"unimplemented_async_call\"}", request_id);
            } else {
                /* 请求里的名字就是点表别名。实参按请求逐槽给：多的由 call.cc 按签名 argc 拒，
                   少的槽它按 0 传。真正的执行在主线程（tc_call_submit 投给 pump），这里只等
                   结果；owner 是设施自己 —— IPC 上来的调用不属于任何产品。 */
                uint64_t ret = 0;
                int rc = tc_call_submit(TC_OWNER_FACILITY, target, args, (unsigned)nargs, 0u,
                                        &ret);
                const char* error = NULL;
                if (rc == TC_ERR_UNKNOWN_ALIAS) error = "bad_alias";
                else if (rc == TC_ERR_ARG) error = "bad_args";
                else if (rc == TC_ERR_NOT_CALLABLE) error = "not_callable";
                /* 调用者是 IPC 线程、不是主线程 —— 所以 PHASE 只可能是「pump 没装」。 */
                else if (rc == TC_ERR_PHASE) error = "pump_missing";
                else if (rc == TC_ERR_QUEUE_FULL) error = "queue_full";
                else if (rc == TC_ERR_BUSY) error = "busy";
                /* 超时与「帧停了」分开报：前者是这次调用太久，后者是根本没人取队列。 */
                else if (rc == TC_ERR_TIMEOUT) {
                    error = agent_pump_stalled() ? "pump_stalled" : "timeout";
                }
                /* 名字来自请求，必须转义：一个没转义的引号就能把整个响应帧拆坏，而调用方
                   会把那当成 transport 故障。 */
                char target_json[IPC_NAME_MAX * 6 + 2];
                json_buf target_body = {target_json, sizeof target_json, 0, 0};
                json_string(&target_body, target);
                int ok = rc == TC_ERR_NONE;
                /* void 点没有返回值：把槽里的 0 当 result 发出去，调用方会以为它真返回了 0。 */
                char result_json[32] = "";
                if (ok && k_points[index].sig != NULL && k_points[index].sig->ret != 0) {
                    snprintf(result_json, sizeof result_json, ",\"result\":%llu",
                             (unsigned long long)ret);
                }
                snprintf(small, sizeof small,
                         "{\"ok\":%s,\"phase\":\"%s\",\"target\":%s%s%s%s%s}",
                         ok ? "true" : "false", ok ? "done" : "failed", target_json,
                         result_json, error ? ",\"error\":\"" : "",
                         error ? error : "", error ? "\"" : "");
            }
        } else if (op == IPC_OP_CALL_POLL || op == IPC_OP_CALL_CANCEL) {
            long long id = 0;
            if (!find_json_long((char*)payload, "call_id", &id) &&
                !find_json_long((char*)payload, "request_id", &id)) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"bad_args\"}");
            } else {
                /* 异步槽 API（submit/poll/cancel）随 call.cc 重写被移除：现在是单飞同步调用，
                   没有可 poll 的对象。op 码与响应字段留着，只把结果降级成「不支持」。 */
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"call_id\":%lld,\"phase\":\"failed\","
                         "\"error\":\"unimplemented_async_call\"}", id);
            }
        } else if (op == IPC_OP_HELLO) {
            build_hello_body(body_buf, sizeof body_buf);
            body = body_buf;
        } else if (op == IPC_OP_PING) {
            snprintf(small, sizeof small, "{\"ok\":true,\"pid\":%lu}",
                     (unsigned long)GetCurrentProcessId());
        } else if (op == IPC_OP_STATUS) {
            build_status_body(body_buf, sizeof body_buf);
            body = body_buf;
        } else if (op == IPC_OP_POINTS_ENABLE || op == IPC_OP_POINTS_DISABLE) {
            /* 请求只带一个 `alias`，没有「全部 re-arm」：那等于把每个点的 owner 各翻一遍，
               让调用方说清楚要动哪个。 */
            point_set_active((const char*)payload, op == IPC_OP_POINTS_ENABLE, small,
                             sizeof small);
        } else if (op == IPC_OP_PRODUCTS) {
            build_products_body(body_buf, sizeof body_buf);
            body = body_buf;
        } else if (op == IPC_OP_PRODUCT_ENABLE || op == IPC_OP_PRODUCT_DISABLE) {
            product_set_active((const char*)payload, op == IPC_OP_PRODUCT_ENABLE, small,
                               sizeof small);
        } else if (op == IPC_OP_CAPTURE_FLUSH) {
            /* §10 的两个落盘时点之一（另一个是进程退出）。环本身不清空，重复 flush 同一批。 */
            if (agent_capture_flush() == 0) {
                snprintf(small, sizeof small, "{\"ok\":true}");
            } else {
                snprintf(small, sizeof small, "{\"ok\":false,\"error\":\"flush_failed\"}");
            }
        } else if (op == IPC_OP_CAPTURE_READ) {
            build_capture_body(body_buf, sizeof body_buf);
            body = body_buf;
        } else {
            snprintf(small, sizeof small, "{\"ok\":false,\"error\":\"unknown_op\"}");
        }
        if (!send_body(pipe, op, flags, request_id, body)) return 0;
    }
}

static DWORD WINAPI server_thread(LPVOID arg) {
    HANDLE pipe = (HANDLE)arg;
    for (;;) {
        BOOL connected = ConnectNamedPipe(pipe, NULL);
        if (!connected && GetLastError() != ERROR_PIPE_CONNECTED) {
            CloseHandle(pipe);
            return 0;
        }
        /* 先认身份再谈协议（§7）：校验不过就断开，不读一个字节。 */
        if (client_allowed(pipe)) (void)serve_one(pipe);
        DisconnectNamedPipe(pipe);
    }
}

int ipc_pipe_open(void) {
    if (g_pipe != NULL) return 0;

    /* 身份与边界先就位：管道一旦 accept，客户端校验与 hello/status 的字段都要用它们。
       sha 算不出来只让字段变 null，不影响起管道；DACL 建不出来则拒绝起管道（见下）。 */
    capture_agent_identity();
    g_game_start_time = process_start_time();
    DWORD session = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
        g_session = session;
        g_session_known = 1;
    }
    int owner_known = capture_owner_sid();

    char name[128];
    snprintf(name, sizeof name, AGENT_PIPE_NAME_FMT, (unsigned long)GetCurrentProcessId());

    SECURITY_DESCRIPTOR descriptor;
    PACL acl = NULL;
    SECURITY_ATTRIBUTES sa;
    if (!owner_known || !build_pipe_security(&sa, &descriptor, &acl)) {
        /* 显式 DACL 建不出来就不起管道：退回 NULL 等于用一个我们说不清内容的描述符，
           而 §13 的「只允许当前用户」是拒绝服务的理由，不是可以降级的东西。 */
        SetLastError(ERROR_ACCESS_DENIED);
        return 1;
    }

    HANDLE pipe = CreateNamedPipeA(
        name, PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
        IPC_PIPE_BUFFER, IPC_PIPE_BUFFER, 0, &sa);
    LocalFree(acl); /* 描述符只看这一次调用，之后不再需要 */
    if (pipe == INVALID_HANDLE_VALUE) return 1;

    g_pipe = pipe;
    return 0;
}

int ipc_thread_start(void) {
    if (g_thread != NULL) return 0;
    if (g_pipe == NULL) {
        /* 管道是接收线程的前提：第 5 步失败了就不该走到第 12 步，这里也不替它补建 ——
           补建成功的管道会让「IPC 起不来 → 一个 hook 都不装」这条承诺失效。 */
        SetLastError(ERROR_INVALID_HANDLE);
        return 1;
    }
    g_thread = CreateThread(NULL, 0, server_thread, g_pipe, 0, NULL);
    if (g_thread == NULL) return 1; /* g_pipe 留着：ipc_stop 照样能关它 */
    return 0;
}

void ipc_stop(void) {
    /* 第一版不强制打断 ConnectNamedPipe；留给进程退出或客户端断开。 */
    if (g_thread != NULL) {
        CloseHandle(g_thread);
        g_thread = NULL;
    }
    if (g_pipe != NULL) {
        CloseHandle(g_pipe);
        g_pipe = NULL;
    }
}
