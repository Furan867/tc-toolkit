/* 本地命名管道端点：帧编解码 + ping/status。
 *
 * 这里不是网络服务：管道名在本机 `\.\pipe\` 下，单实例、单连接；外部 Python 用
 * libs/game_ipc.py 连接。协议头与 Python 的 HEADER 一致：
 *
 *   [4B total_len][1B version][1B op][2B flags][4B request_id][payload]
 *
 * payload 是 UTF-8 JSON；第一版忽略请求 payload，只回固定 JSON。所有字节读写都做
 * 短读/短写循环，不能用一次 ReadFile/WriteFile 的返回值当完整帧。
 */
#include "ipc.h"

#include "agent.h"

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
#define IPC_PIPE_BUFFER (64u * 1024u)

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

/* 一次连接内的请求循环。请求体不解析；未知 op 回错误 JSON，不崩。 */
static int serve_one(HANDLE pipe) {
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
        unsigned char drain[256];
        while (payload_len != 0) {
            DWORD chunk = payload_len > sizeof drain ? (DWORD)sizeof drain : payload_len;
            if (!read_exact(pipe, drain, chunk)) return 0;
            payload_len -= chunk;
        }

        char body[128];
        if (op == IPC_OP_PING || op == IPC_OP_HELLO) {
            snprintf(body, sizeof body, "{\"ok\":true,\"pid\":%lu}", (unsigned long)GetCurrentProcessId());
        } else if (op == IPC_OP_STATUS) {
            snprintf(body, sizeof body,
                     "{\"ok\":true,\"pid\":%lu,\"hooks\":[],\"phase\":\"v1-skeleton\"}",
                     (unsigned long)GetCurrentProcessId());
        } else {
            snprintf(body, sizeof body, "{\"ok\":false,\"error\":\"unknown_op\"}");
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
