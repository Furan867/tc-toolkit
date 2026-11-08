/* 本地命名管道端点：帧编解码 + ping/status。
 *
 * 这里不是网络服务：管道名在本机 `\.\pipe\` 下，单实例、单连接；外部 Python 用
 * libs/game_ipc.py 连接。协议头与 Python 的 HEADER 一致：
 *
 *   [4B total_len][1B version][1B op][2B flags][4B request_id][payload]
 *
 * payload 是 UTF-8 JSON；`status` 回画像的 profile_id 与 target 表（spec §9），并报当前已安装
 * 的 hook 名与 agent 自身身份；`hello` 按 §7 冻结的字段回协议版本与边界。请求 payload 只有
 * `call` / `hook.install` / `call.poll` / `call.cancel` 解析，其余忽略。
 *
 * 安全边界（§7）：管道只在本会话、只给当前用户；连上之后再按 PID/session/SID 认一次身份 ——
 * 管道名里带着 pid、可以猜，「谁能连」不能只靠 DACL。
 * 所有字节读写都做短读/短写循环，不能用一次 ReadFile/WriteFile 的返回值当完整帧。
 */
#include "ipc.h"

#include "agent.h"
#include "call.h"
#include "capture.h"
#include "forward.h"
#include "hooks.h"
#include "profile.h"
#include "pump.h"

#include <aclapi.h>
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define IPC_VERSION 1
#define IPC_MAX_FRAME (64u * 1024u)
#define IPC_HEADER_SIZE 12u
#define IPC_OP_HELLO 1u
#define IPC_OP_PING 2u
#define IPC_OP_STATUS 3u
#define IPC_OP_CAPTURE_READ 6u
#define IPC_OP_CALL 7u
#define IPC_OP_CALL_POLL 8u
#define IPC_OP_CALL_CANCEL 9u
#define IPC_OP_HOOK_INSTALL 4u
#define IPC_OP_HOOK_DISABLE 5u
#define IPC_OP_AGENT_STOP 10u
#define IPC_PIPE_BUFFER (64u * 1024u)
/* status 的 body 上限：已知名字表 7 条 + 画像里多出来的，每条两百多字节。装不下时不发半截
   JSON（客户端连「哪段坏了」都看不出来），改发一条明确的错误。 */
#define IPC_STATUS_BODY (16u * 1024u)
#define IPC_CAPTURE_BODY (16u * 1024u)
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
static char g_agent_sha[AGENT_PROFILE_ID_MAX];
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
        char hex[AGENT_PROFILE_ID_MAX];
        hex[0] = '\0';
        forward_sha256_hex(bytes, size, hex); /* 失败时不动 hex */
        HeapFree(GetProcessHeap(), 0, bytes);
        if (strlen(hex) == AGENT_PROFILE_ID_MAX - 1) memcpy(g_agent_sha, hex, sizeof hex);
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
    put_u32(header + 0, (uint32_t)total);
    header[4] = IPC_VERSION;
    header[5] = op;
    put_u16(header + 6, flags);
    put_u32(header + 8, request_id);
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

/* `rva` 按画像文件里的拼写发（"0x" + 小写十六进制、不留前导零）：Python 侧能直接拿字符串
和文件里的字段比，不必知道 agent 内部存的是什么类型。 */
static void json_hex_string(json_buf* out, uint64_t value) {
    static const char kDigits[] = "0123456789abcdef";
    char text[19]; /* "0x" + 16 位 + NUL */
    size_t used = sizeof text - 1;
    text[used] = '\0';
    do {
        text[--used] = kDigits[value & 0xfu];
        value >>= 4;
    } while (value != 0);
    text[--used] = 'x';
    text[--used] = '0';
    json_raw(out, "\"");
    json_raw(out, text + used);
    json_raw(out, "\"");
}

/* `prologue_hex` 同 `json_hex_string`，只是源是字节。目标里存的长度已由 profile 校验过 ≤
AGENT_PROFILE_PROLOGUE_MAX，这里再夹一道，免得定长缓冲被上游改动打穿。 */
static void json_hex_bytes(json_buf* out, const unsigned char* bytes, size_t count) {
    static const char kDigits[] = "0123456789abcdef";
    char text[2 * AGENT_PROFILE_PROLOGUE_MAX + 1];
    size_t used = 0;
    for (size_t i = 0; i < count && used + 2 < sizeof text; ++i) {
        text[used++] = kDigits[bytes[i] >> 4];
        text[used++] = kDigits[bytes[i] & 0x0fu];
    }
    text[used] = '\0';
    json_raw(out, "\"");
    json_raw(out, text);
    json_raw(out, "\"");
}

/* target 是否可用：call-only target（sim_do）没装 hook 也算 ok；其余必须真的装上。 */
static int target_available(const agent_target* target) {
    return target->call_allowed || agent_hooks_installed(target->name);
}

static const agent_target* find_target(const agent_profile* profile, const char* name) {
    if (profile == NULL || name == NULL) return NULL;
    for (size_t i = 0; i < profile->target_count; ++i) {
        if (strcmp(profile->targets[i].name, name) == 0) return &profile->targets[i];
    }
    return NULL;
}

/* agent 认识的名字（spec §6.1 的第一批候选 + §6.3 的 pump），顺序即 status 里的顺序。
   为什么 agent 自己存一份：status 要报逐 target 的 `unsupported`（画像里没有这个名字），而画像
   只能告诉你「有哪几条」—— 没一份独立名字表就说不出「本该有、这次没有」；这与「有但装不上」的
   `unavailable` 是两种处置（§9），不能合成一种。 */
static const char* const kKnownTargets[] = {
    "parse_state", "preorder", "jit", "pump", "sim_do", "send_command", "load_schematic",
};

#define IPC_KNOWN_TARGETS (sizeof kKnownTargets / sizeof kKnownTargets[0])

static int known_target(const char* name) {
    for (size_t i = 0; i < IPC_KNOWN_TARGETS; ++i) {
        if (strcmp(kKnownTargets[i], name) == 0) return 1;
    }
    return 0;
}

/* 进程 state（§9）：`unsupported` 只表示画像未知、一个 hook 都没装；`partial` 是画像有但逐
   target 有装不上的。`absent` 由客户端产出（目标进程不在 / 没留下 agent.pipe），agent 不报。 */
static const char* process_state(void) {
    const agent_profile* profile = agent_profile_current();
    if (profile == NULL) return "unsupported";
    for (size_t i = 0; i < profile->target_count; ++i) {
        if (!target_available(&profile->targets[i])) return "partial";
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

/* 逐 target 的一条：画像给的全字段（客户端要拿 rva/prologue 与磁盘上的画像交叉核对）。 */
static void json_target(json_buf* out, const agent_target* target) {
    json_raw(out, "{\"name\":");
    json_string(out, target->name);
    json_raw(out, ",\"coff_name\":");
    json_string(out, target->coff_name);
    json_raw(out, ",\"rva\":");
    json_hex_string(out, target->rva);
    json_raw(out, ",\"prologue_len\":");
    json_uint(out, (unsigned long long)target->prologue_len);
    json_raw(out, ",\"prologue_hex\":");
    json_hex_bytes(out, target->prologue, target->prologue_len);
    json_raw(out, ",\"hookable\":");
    json_raw(out, target->hookable ? "true" : "false");
    json_raw(out, ",\"call_allowed\":");
    json_raw(out, target->call_allowed ? "true" : "false");
    json_raw(out, ",\"installed\":");
    json_raw(out, agent_hooks_installed(target->name) ? "true" : "false");
    json_raw(out, ",\"count\":");
    json_uint(out, agent_hooks_count(target->name));
    json_raw(out, ",\"state\":");
    json_string(out, target_available(target) ? "ok" : "unavailable");
    json_raw(out, "}");
}

/* status：进程 state + 画像 id + target 表（spec §9）。 */
static void build_status_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';

    json_buf body = {out, cap, 0, 0};
    const agent_profile* profile = agent_profile_current();

    json_raw(&body, "{\"ok\":true,\"pid\":");
    json_uint(&body, (unsigned long long)GetCurrentProcessId());
    json_agent_identity(&body);
    json_raw(&body, ",\"state\":");
    json_string(&body, process_state());
    json_raw(&body, ",\"profile_id\":");
    if (profile == NULL) {
        /* 画像未知：逐 target 一律 unsupported，报 N 条同样的状态没有信息量 —— 顶层 state 已经说了
           这件事，`absent`/`unsupported` 的分派在客户端那边（§9）。 */
        json_raw(&body, "null,\"targets\":[],\"hooks\":[],\"profile_error\":");
        json_string(&body, agent_profile_reason(agent_profile_state()));
    } else {
        json_string(&body, profile->profile_id);
        json_raw(&body, ",\"targets\":[");
        int first = 1;
        for (size_t i = 0; i < IPC_KNOWN_TARGETS; ++i) {
            const agent_target* target = find_target(profile, kKnownTargets[i]);
            if (!first) json_raw(&body, ",");
            first = 0;
            if (target != NULL) {
                json_target(&body, target);
            } else {
                /* 名字在表内（agent 认识），这个画像里没有 —— 这是 unsupported，不是 unavailable。 */
                json_raw(&body, "{\"name\":");
                json_string(&body, kKnownTargets[i]);
                json_raw(&body, ",\"state\":\"unsupported\"}");
            }
        }
        /* 画像里有、名字表里没有的也照报：将来加 target 只改画像时，不能因为它不在这份表里就
           从 status 里悄掉。 */
        for (size_t i = 0; i < profile->target_count; ++i) {
            if (known_target(profile->targets[i].name)) continue;
            if (!first) json_raw(&body, ",");
            first = 0;
            json_target(&body, &profile->targets[i]);
        }
        json_raw(&body, "],\"hooks\":[");
        const char* names[8];
        size_t hook_count = agent_hooks_names(names, 8);
        for (size_t i = 0; i < hook_count; ++i) {
            if (i != 0) json_raw(&body, ",");
            json_string(&body, names[i]);
        }
        json_raw(&body, "],\"hooks_enabled\":");
        json_raw(&body, agent_hooks_enabled() ? "true" : "false");
        json_raw(&body, ",\"hooks_active\":");
        json_raw(&body, agent_hooks_enabled() ? "true" : "false");
        uint64_t first_seq = 0, last = 0, dropped = 0, truncated = 0;
        agent_capture_stats(&first_seq, &last, &dropped, &truncated);
        json_raw(&body, ",\"capture\":{\"first_seq\":");
        json_uint(&body, first_seq);
        json_raw(&body, ",\"last_seq\":");
        json_uint(&body, last);
        json_raw(&body, ",\"dropped\":");
        json_uint(&body, dropped);
        json_raw(&body, ",\"truncated\":");
        json_uint(&body, truncated);
        json_raw(&body, "}");
    }
    /* pump 停摆（§6.3 / §9 的 `pump_stalled`）：两处都要报 —— 调用方据它区分「pump 没装」与
       「pump 装了但不走」，不必自己拿 ticks 算阈值（阈值只在 pump.c 一处定义）。 */
    json_raw(&body, ",\"pump_ticks\":");
    json_uint(&body, agent_pump_ticks());
    json_raw(&body, ",\"pump_stalled\":");
    json_raw(&body, agent_pump_stalled() ? "true" : "false");
    json_raw(&body, "}");

    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"status_overflow\"}";
        if (sizeof kFallback <= cap) memcpy(out, kFallback, sizeof kFallback);
        else out[0] = '\0';
    }
}

/* hello（§7）：字段名就是协议 —— 加/改任一字段都要升 protocol_version。帧头版本不匹配由
   serve_one 先拦；这里的 protocol_version 是让对端必要时再核一次。 */
static void build_hello_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';
    json_buf body = {out, cap, 0, 0};
    const agent_profile* profile = agent_profile_current();

    json_raw(&body, "{\"ok\":true,\"protocol_version\":");
    json_uint(&body, IPC_VERSION);
    json_raw(&body, ",\"max_frame\":");
    json_uint(&body, IPC_MAX_FRAME);
    json_agent_identity(&body);
    json_raw(&body, ",\"game_pid\":");
    json_uint(&body, (unsigned long long)GetCurrentProcessId());
    json_raw(&body, ",\"game_start_time\":");
    json_uint(&body, g_game_start_time);
    json_raw(&body, ",\"profile_id\":");
    if (profile != NULL) json_string(&body, profile->profile_id);
    else json_raw(&body, "null");
    json_raw(&body, ",\"state\":");
    json_string(&body, process_state());
    json_raw(&body, "}");

    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"hello_overflow\"}";
        if (sizeof kFallback <= cap) memcpy(out, kFallback, sizeof kFallback);
        else out[0] = '\0';
    }
}

/* capture.read：只读快照，不消费；请求体不解析（第一版没有游标参数）。 */
static void build_capture_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = 0;
    agent_capture_flush();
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

static int find_json_args(const char* json, long long* first, long long* second) {
    const char* p = find_key(json, "args");
    if (p == NULL) return 0;
    p = strchr(p, '[');
    if (p == NULL) return 0;
    ++p;
    for (int i = 0; i < 2; ++i) {
        p = skip_json_space(p);
        char* end = NULL;
        long long value = strtoll(p, &end, 10);
        if (end == p) return 0;
        if (i == 0) *first = value;
        else *second = value;
        p = skip_json_space(end);
        if (i == 0 && *p != ',') return 0;
        if (i == 0) ++p;
    }
    return 1;
}

/* 错误 + 名字一条：名字来自请求或画像，**必须转义** —— 一个没转义的引号就足以把整个响应帧
   拆坏，而调用方会把那当成 transport 故障。 */
static void write_target_error(char* out, size_t cap, const char* error, const char* target) {
    json_buf body = {out, cap, 0, 0};
    json_raw(&body, "{\"ok\":false,\"error\":");
    json_string(&body, error);
    json_raw(&body, ",\"target\":");
    json_string(&body, target);
    json_raw(&body, "}");
    /* 转义后仍装不下：宁可丢掉名字，不能丢掉错误码。 */
    if (body.overflow) snprintf(out, cap, "{\"ok\":false,\"error\":\"%s\"}", error);
}

/* call 只认名字 + 已落地的调用桩（§6.5）：画像的 `call_allowed` 是门，桩是能力，两者都要过。
   现在只有 sim_do 有桩 —— 画像把 `call_allowed` 标在别的名字上时也不能调：拿 sim_do 的语义
   去调另一个函数比报错危险得多。 */
static int call_target_allowed(const char* name) {
    const agent_target* target = find_target(agent_profile_current(), name);
    return target != NULL && target->call_allowed && strcmp(name, "sim_do") == 0;
}

/* 一次连接内的请求循环。未知 op 回错误 JSON，不崩。 */
static int serve_one(HANDLE pipe) {
    /* status 的 body 只在这条线程上用（16 KiB），不占全局也不每次堆分配。 */
    char status[IPC_STATUS_BODY];
    char error_body[192];

    for (;;) {
        unsigned char header[IPC_HEADER_SIZE];
        if (!read_exact(pipe, header, (DWORD)sizeof header)) return 0;
        uint32_t total = get_u32(header + 0);
        unsigned char version = header[4];
        unsigned char op = header[5];
        uint16_t flags = get_u16(header + 6);
        uint32_t request_id = get_u32(header + 8);
        if (total < IPC_HEADER_SIZE || total > IPC_MAX_FRAME) return 0; /* 长度不一致直接断连（§7） */
        if (version != IPC_VERSION) {
            /* 版本不兼容**不是断连**（§7）：先说清 expected/got，再关；否则对端只看到「连不上」，
               分不出「agent 版本不对」与「没起来」。*/
            snprintf(error_body, sizeof error_body,
                     "{\"status\":\"error\",\"error\":\"protocol_mismatch\","
                     "\"payload\":{\"expected\":%u,\"got\":%u}}",
                     (unsigned)IPC_VERSION, (unsigned)version);
            (void)send_body(pipe, op, flags, request_id, error_body);
            return 0;
        }

        uint32_t payload_len = total - IPC_HEADER_SIZE;
        /* call 需要读 command/cycle；其余 op 只丢弃 payload。上限按 4 KiB 处理，
           超过就直接断连（协议有 max_frame，正常客户端不会发巨型 call）。 */
        unsigned char payload[4096];
        if (payload_len >= sizeof payload) return 0;
        if (payload_len != 0 && !read_exact(pipe, payload, payload_len)) return 0;
        payload[payload_len] = 0;

        char small[256];
        const char* body = small;
        if (op == IPC_OP_CALL) {
            char target[AGENT_PROFILE_NAME_MAX];
            long long command = 0;
            long long cycle = 0;
            int have_target = find_json_string((char*)payload, "target", target,
                                               sizeof target);
            int have_args = find_json_args((char*)payload, &command, &cycle);
            if (!have_args) {
                int have_command = find_json_long((char*)payload, "command", &command);
                int have_cycle = find_json_long((char*)payload, "cycle", &cycle);
                if (!have_command || !have_cycle) have_args = 0;
                else have_args = 1;
            }
            /* 给了 `target` 但不是（装得下的）字符串：那是请求形状不符，不是「表外的名字」。 */
            int target_malformed = !have_target && find_key((char*)payload, "target") != NULL;
            if (target_malformed) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"bad_args\"}");
            } else if (!have_target || !call_target_allowed(target)) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"unsupported_target\"}");
            } else if (!have_args) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"bad_args\"}");
            } else {
                int async = strstr((char*)payload, "\"async\":true") != NULL;
                if (async) {
                    int rc = agent_call_submit((unsigned char)command, cycle, request_id);
                    const char* error = NULL;
                    if (rc == AGENT_CALL_NO_PUMP) error = "pump_missing";
                    else if (rc == AGENT_CALL_BUSY) error = "busy";
                    else if (rc == AGENT_CALL_PUMP_STALLED) error = "pump_stalled";
                    snprintf(small, sizeof small,
                             "{\"ok\":%s,\"phase\":\"%s\",\"call_id\":%u,"
                             "\"target\":\"sim_do\",\"command\":%lld,"
                             "\"cycle\":%lld%s%s%s}",
                             error ? "false" : "true", error ? "failed" : "not_started",
                             request_id, command, cycle,
                             error ? ",\"error\":\"" : "", error ? error : "",
                             error ? "\"" : "");
                } else {
                    int rc = agent_call_sim_do((unsigned char)command, cycle);
                    const char* error = NULL;
                    if (rc == AGENT_CALL_NO_PUMP) error = "pump_missing";
                    else if (rc == AGENT_CALL_BUSY) error = "busy";
                    else if (rc == AGENT_CALL_TIMEOUT) error = "timeout";
                    else if (rc == AGENT_CALL_PUMP_STALLED) error = "pump_stalled";
                    int ok = rc == AGENT_CALL_OK;
                    snprintf(small, sizeof small,
                             "{\"ok\":%s,\"phase\":\"%s\",\"target\":\"sim_do\","
                             "\"command\":%lld,\"cycle\":%lld%s%s%s}",
                             ok ? "true" : "false", ok ? "done" : "failed",
                             command, cycle, error ? ",\"error\":\"" : "",
                             error ? error : "", error ? "\"" : "");
                }
            }
        } else if (op == IPC_OP_CALL_POLL || op == IPC_OP_CALL_CANCEL) {
            long long id = 0;
            if (!find_json_long((char*)payload, "call_id", &id) &&
                !find_json_long((char*)payload, "request_id", &id)) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"phase\":\"failed\","
                         "\"error\":\"bad_args\"}");
            } else if (op == IPC_OP_CALL_CANCEL) {
                int canceled = agent_call_cancel((uint32_t)id);
                snprintf(small, sizeof small,
                         "{\"ok\":%s,\"call_id\":%lld,\"phase\":\"%s\"%s}",
                         canceled ? "true" : "false", id,
                         canceled ? "canceled" : "executing",
                         canceled ? "" : ",\"error\":\"cannot_cancel\"");
            } else {
                const char* phase = "failed";
                int rc = AGENT_CALL_OK;
                if (!agent_call_poll((uint32_t)id, &phase, &rc)) {
                    snprintf(small, sizeof small,
                             "{\"ok\":false,\"call_id\":%lld,\"phase\":\"failed\","
                             "\"error\":\"unknown_call\"}", id);
                } else {
                    const char* error = NULL;
                    if (rc == AGENT_CALL_NO_PUMP) error = "pump_missing";
                    else if (rc == AGENT_CALL_BUSY) error = "busy";
                    else if (rc == AGENT_CALL_TIMEOUT) error = "timeout";
                    else if (rc == AGENT_CALL_PUMP_STALLED) error = "pump_stalled";
                    if (strcmp(phase, "failed") != 0) error = NULL;
                    snprintf(small, sizeof small,
                             "{\"ok\":true,\"call_id\":%lld,\"phase\":\"%s\"%s%s%s}",
                             id, phase, error ? ",\"error\":\"" : "",
                             error ? error : "", error ? "\"" : "");
                }
            }
        } else if (op == IPC_OP_HELLO) {
            build_hello_body(status, sizeof status);
            body = status;
        } else if (op == IPC_OP_PING) {
            snprintf(small, sizeof small, "{\"ok\":true,\"pid\":%lu}",
                     (unsigned long)GetCurrentProcessId());
        } else if (op == IPC_OP_STATUS) {
            build_status_body(status, sizeof status);
            body = status;
        } else if (op == IPC_OP_HOOK_INSTALL) {
            /* 可选的 `target`：给了就按白名单校验，没给就是「全部 re-arm」。
               名字必须能在画像里找到 —— 画像里没有这个名字就是 `unsupported_target`
               （与 `unavailable` 不同：后者是表里有、这次装不上，§9）。 */
            char target[AGENT_PROFILE_NAME_MAX];
            int named = find_json_string((char*)payload, "target", target, sizeof target);
            int malformed = !named && find_key((char*)payload, "target") != NULL;
            const agent_target* wanted =
                named ? find_target(agent_profile_current(), target) : NULL;
            if (malformed || find_key((char*)payload, "args") != NULL) {
                /* hook.install 的签名只有一个可选名字：带 args，或者名字不是字符串，都是形状不符。 */
                snprintf(small, sizeof small, "{\"ok\":false,\"error\":\"bad_args\"}");
            } else if (named && wanted == NULL) {
                snprintf(small, sizeof small,
                         "{\"ok\":false,\"error\":\"unsupported_target\"}");
            } else if (named && (!wanted->hookable || !agent_hooks_installed(wanted->name))) {
                write_target_error(small, sizeof small, "hook_unavailable", wanted->name);
            } else {
                /* v1 的 enable 是全局 re-arm（disable 同理），per-target 未落地：`target` 在这里只
                   做白名单校验，实际结果看 status 的逐 target `state`；名字不回显 —— 调用方刚发过。 */
                agent_hooks_enable();
                snprintf(small, sizeof small, "{\"ok\":true,\"enabled\":true}");
            }
        } else if (op == IPC_OP_HOOK_DISABLE) {
            agent_hooks_disable();
            snprintf(small, sizeof small, "{\"ok\":true,\"disabled\":true}");
        } else if (op == IPC_OP_AGENT_STOP) {
            agent_hooks_disable();
            agent_capture_flush();
            snprintf(small, sizeof small, "{\"ok\":true,\"stopped\":true}");
        } else if (op == IPC_OP_CAPTURE_READ) {
            char capture[IPC_CAPTURE_BODY];
            build_capture_body(capture, sizeof capture);
            body = capture;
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

int ipc_start(void) {
    if (g_thread != NULL) return 0;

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
           而 §7 的「只允许当前用户」是拒绝服务的理由，不是可以降级的东西。 */
        return 1;
    }

    HANDLE pipe = CreateNamedPipeA(
        name, PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
        IPC_PIPE_BUFFER, IPC_PIPE_BUFFER, 0, &sa);
    LocalFree(acl); /* 描述符只看这一次调用，之后不再需要 */
    if (pipe == INVALID_HANDLE_VALUE) return 1;

    g_pipe = pipe;
    g_thread = CreateThread(NULL, 0, server_thread, pipe, 0, NULL);
    if (g_thread == NULL) {
        CloseHandle(pipe);
        g_pipe = NULL;
        return 1;
    }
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
