/* 本地命名管道端点：帧编解码 + ping/status。
 *
 * 这里不是网络服务：管道名在本机 `\.\pipe\` 下，单实例、单连接；外部 Python 用
 * libs/game_ipc.py 连接。协议头与 Python 的 HEADER 一致：
 *
 *   [4B total_len][1B version][1B op][2B flags][4B request_id][payload]
 *
 * payload 是 UTF-8 JSON；第一版忽略请求 payload。`status` 回画像的 profile_id 与 target 表
 * （spec §9），并报当前已安装的 hook 名。
 * 所有字节读写都做短读/短写循环，不能用一次 ReadFile/WriteFile 的返回值当完整帧。
 */
#include "ipc.h"

#include "agent.h"
#include "call.h"
#include "capture.h"
#include "hooks.h"
#include "profile.h"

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
/* status 的 body 上限：profile_id + 每条 target 的六个字段，16 条加起来约 5 KiB。
   装不下时不发半截 JSON（客户端连「哪段坏了」都看不出来），改发一条明确的错误。 */
#define IPC_STATUS_BODY (8u * 1024u)
#define IPC_CAPTURE_BODY (16u * 1024u)
#define IPC_CAPTURE_MAX_RECORDS 64u

static HANDLE g_thread = NULL;
static HANDLE g_pipe = NULL;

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

/* status：进程 state + 画像 id + target 表（spec §9）。 */
static void build_status_body(char* out, size_t cap) {
    if (cap == 0) return;
    out[0] = '\0';

    json_buf body = {out, cap, 0, 0};
    const agent_profile* profile = agent_profile_current();

    json_raw(&body, "{\"ok\":true,\"pid\":");
    json_uint(&body, (unsigned long long)GetCurrentProcessId());
    if (profile == NULL) {
        json_raw(&body,
                 ",\"state\":\"unsupported\",\"profile_id\":null,\"targets\":[],"
                 "\"hooks\":[],\"profile_error\":");
        json_string(&body, agent_profile_reason(agent_profile_state()));
        json_raw(&body, "}");
    } else {
        int partial = 0;
        for (size_t i = 0; i < profile->target_count; ++i) {
            if (!target_available(&profile->targets[i])) {
                partial = 1;
                break;
            }
        }
        json_raw(&body, partial ? ",\"state\":\"partial\",\"profile_id\":"
                                : ",\"state\":\"loaded\",\"profile_id\":");
        json_string(&body, profile->profile_id);
        json_raw(&body, ",\"targets\":[");
        for (size_t i = 0; i < profile->target_count; ++i) {
            const agent_target* target = &profile->targets[i];
            if (i != 0) json_raw(&body, ",");
            json_raw(&body, "{\"name\":");
            json_string(&body, target->name);
            json_raw(&body, ",\"coff_name\":");
            json_string(&body, target->coff_name);
            json_raw(&body, ",\"rva\":");
            json_hex_string(&body, target->rva);
            json_raw(&body, ",\"prologue_len\":");
            json_uint(&body, (unsigned long long)target->prologue_len);
            json_raw(&body, ",\"prologue_hex\":");
            json_hex_bytes(&body, target->prologue, target->prologue_len);
            json_raw(&body, ",\"hookable\":");
            json_raw(&body, target->hookable ? "true" : "false");
            json_raw(&body, ",\"call_allowed\":");
            json_raw(&body, target->call_allowed ? "true" : "false");
            json_raw(&body, ",\"installed\":");
            json_raw(&body, agent_hooks_installed(target->name) ? "true" : "false");
            json_raw(&body, ",\"count\":");
            json_uint(&body, agent_hooks_count(target->name));
            json_raw(&body, ",\"state\":");
            json_string(&body, target_available(target) ? "ok" : "unavailable");
            json_raw(&body, "}");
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
        uint64_t first = 0, last = 0, dropped = 0, truncated = 0;
        agent_capture_stats(&first, &last, &dropped, &truncated);
        json_raw(&body, ",\"capture\":{\"first_seq\":");
        json_uint(&body, first);
        json_raw(&body, ",\"last_seq\":");
        json_uint(&body, last);
        json_raw(&body, ",\"dropped\":");
        json_uint(&body, dropped);
        json_raw(&body, ",\"truncated\":");
        json_uint(&body, truncated);
        json_raw(&body, "}}");
    }

    if (body.overflow) {
        static const char kFallback[] = "{\"ok\":false,\"error\":\"status_overflow\"}";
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

/* 一次连接内的请求循环。未知 op 回错误 JSON，不崩。 */
static int serve_one(HANDLE pipe) {
    /* status 的 body 只在这条线程上用（8 KiB），不占全局也不每次堆分配。 */
    char status[IPC_STATUS_BODY];

    for (;;) {
        unsigned char header[IPC_HEADER_SIZE];
        if (!read_exact(pipe, header, (DWORD)sizeof header)) return 0;
        uint32_t total = get_u32(header + 0);
        unsigned char version = header[4];
        unsigned char op = header[5];
        uint16_t flags = get_u16(header + 6);
        uint32_t request_id = get_u32(header + 8);
        if (version != IPC_VERSION || total < IPC_HEADER_SIZE || total > IPC_MAX_FRAME) return 0;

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
            if (!have_target || strcmp(target, "sim_do") != 0) {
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
                    if (strcmp(phase, "failed") != 0) error = NULL;
                    snprintf(small, sizeof small,
                             "{\"ok\":true,\"call_id\":%lld,\"phase\":\"%s\"%s%s%s}",
                             id, phase, error ? ",\"error\":\"" : "",
                             error ? error : "", error ? "\"" : "");
                }
            }
        } else if (op == IPC_OP_PING || op == IPC_OP_HELLO) {
            snprintf(small, sizeof small, "{\"ok\":true,\"pid\":%lu}",
                     (unsigned long)GetCurrentProcessId());
        } else if (op == IPC_OP_STATUS) {
            build_status_body(status, sizeof status);
            body = status;
        } else if (op == IPC_OP_HOOK_INSTALL) {
            agent_hooks_enable();
            snprintf(small, sizeof small, "{\"ok\":true,\"enabled\":true}");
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
        (void)serve_one(pipe);
        DisconnectNamedPipe(pipe);
    }
}

int ipc_start(void) {
    if (g_thread != NULL) return 0;

    char name[128];
    snprintf(name, sizeof name, AGENT_PIPE_NAME_FMT, (unsigned long)GetCurrentProcessId());

    HANDLE pipe = CreateNamedPipeA(name, PIPE_ACCESS_DUPLEX,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1,
                                   IPC_PIPE_BUFFER, IPC_PIPE_BUFFER, 0, NULL);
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
