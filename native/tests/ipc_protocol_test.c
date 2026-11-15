/* 外部协议层的离线判据：进程里真起一条管道端点，用一个同协议的客户端发 ping / status，读回一帧。
 *
 * 为什么能离线：`ipc_pipe_open` 只建管道、`ipc_thread_start` 只起接收线程 —— 两个入口都不要求设施
 * 到 READY，也不碰 hook（`ipc.hh` 把它们切成两段正是为此）。所以测试进程里能有一条真的协议通路。
 *
 * 覆盖到哪、覆盖不到哪：这里验的是「帧编解码 + op 分派 + 响应形状」。**`call` 的成功那条腿
 * 离线到不了** —— 它要一个真装上、真能执行的游戏函数（`tc_call_submit` 回 NONE 之前要过 pump
 * 与 detour），所以那是真机判据。
 *
 * 客户端照 `libs/game_ipc.py` 的形状手写：帧头 `<IBBHI`，客户端安全位必须带上 —— 与「服务端只认
 * 当前用户、当前会话」是同一条边界的两侧。
 */
#include "control/ipc.hh"

#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_failures;

static void check(int ok, const char* what, int line) {
    if (ok) return;
    fprintf(stderr, "FAIL line %d: %s\n", line, what);
    g_failures += 1;
}

#define CHECK(cond) check((cond) != 0, #cond, __LINE__)

/* 收到的帧。body 装不下时不截断着往下判：半截 JSON 上的断言结果没有意义。 */
typedef struct {
    unsigned char version;
    unsigned char op;
    uint16_t      flags;
    uint32_t      request_id;
    char          body[4096];
} frame_in;

static int write_all(HANDLE pipe, const void* data, DWORD count) {
    const unsigned char* p = (const unsigned char*)data;
    DWORD sent = 0;
    while (sent < count) {
        DWORD n = 0;
        if (!WriteFile(pipe, p + sent, count - sent, &n, NULL) || n == 0) return 0;
        sent += n;
    }
    return 1;
}

static int read_all(HANDLE pipe, void* out, DWORD count) {
    unsigned char* p = (unsigned char*)out;
    DWORD got = 0;
    while (got < count) {
        DWORD n = 0;
        if (!ReadFile(pipe, p + got, count - got, &n, NULL) || n == 0) return 0;
        got += n;
    }
    return 1;
}

/* 帧头字段按线上字节拼，不拿结构体去套：`facility_wire.h` 说的是排布，不是内存布局。 */
static int send_frame(HANDLE pipe, unsigned version, unsigned char op, uint32_t request_id) {
    size_t total = IPC_HEADER_SIZE;
    unsigned char header[IPC_HEADER_SIZE];
    header[TC_WIRE_HDR_TOTAL] = (unsigned char)(total & 0xffu);
    header[TC_WIRE_HDR_TOTAL + 1] = (unsigned char)((total >> 8) & 0xffu);
    header[TC_WIRE_HDR_TOTAL + 2] = (unsigned char)((total >> 16) & 0xffu);
    header[TC_WIRE_HDR_TOTAL + 3] = (unsigned char)((total >> 24) & 0xffu);
    header[TC_WIRE_HDR_VERSION] = (unsigned char)version;
    header[TC_WIRE_HDR_OP] = op;
    header[TC_WIRE_HDR_FLAGS] = 0;
    header[TC_WIRE_HDR_FLAGS + 1] = 0;
    header[TC_WIRE_HDR_REQUEST_ID] = (unsigned char)(request_id & 0xffu);
    header[TC_WIRE_HDR_REQUEST_ID + 1] = (unsigned char)((request_id >> 8) & 0xffu);
    header[TC_WIRE_HDR_REQUEST_ID + 2] = (unsigned char)((request_id >> 16) & 0xffu);
    header[TC_WIRE_HDR_REQUEST_ID + 3] = (unsigned char)((request_id >> 24) & 0xffu);
    return write_all(pipe, header, (DWORD)sizeof header);
}

static uint32_t get_u32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int recv_frame(HANDLE pipe, frame_in* out) {
    unsigned char header[IPC_HEADER_SIZE];
    if (!read_all(pipe, header, (DWORD)sizeof header)) return 0;
    const uint32_t total = get_u32(header + TC_WIRE_HDR_TOTAL);
    if (total < IPC_HEADER_SIZE || total > IPC_MAX_FRAME) return 0;
    const uint32_t payload_len = total - IPC_HEADER_SIZE;
    if (payload_len >= sizeof out->body) return 0;
    out->version = header[TC_WIRE_HDR_VERSION];
    out->op = header[TC_WIRE_HDR_OP];
    out->flags = (uint16_t)((uint16_t)header[TC_WIRE_HDR_FLAGS] |
                            ((uint16_t)header[TC_WIRE_HDR_FLAGS + 1] << 8));
    out->request_id = get_u32(header + TC_WIRE_HDR_REQUEST_ID);
    if (payload_len != 0 && !read_all(pipe, out->body, (DWORD)payload_len)) return 0;
    out->body[payload_len] = '\0';
    return 1;
}

/* 单实例管道：上一次连接还没被服务端 DisconnectNamedPipe 掉时 CreateFile 会回 ERROR_PIPE_BUSY，
   那不是失败，只是要等一下。 */
static HANDLE connect_client(const char* name) {
    for (int attempt = 0; attempt < 200; ++attempt) {
        HANDLE pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                                  TC_WIRE_CLIENT_SECURITY_FLAGS, NULL);
        if (pipe != INVALID_HANDLE_VALUE) return pipe;
        if (GetLastError() != ERROR_PIPE_BUSY) return INVALID_HANDLE_VALUE;
        if (!WaitNamedPipeA(name, 50)) return INVALID_HANDLE_VALUE;
    }
    return INVALID_HANDLE_VALUE;
}

int main(void) {
    if (ipc_pipe_open() != 0) {
        fprintf(stderr, "ipc_pipe_open failed: %lu\n", (unsigned long)GetLastError());
        return 2;
    }
    if (ipc_thread_start() != 0) {
        fprintf(stderr, "ipc_thread_start failed: %lu\n", (unsigned long)GetLastError());
        return 2;
    }

    char name[128];
    snprintf(name, sizeof name, AGENT_PIPE_NAME_FMT, (unsigned long)GetCurrentProcessId());

    HANDLE pipe = connect_client(name);
    if (pipe == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "连不上 %s: %lu\n", name, (unsigned long)GetLastError());
        return 2;
    }

    frame_in frame;
    char     want[64];

    /* ---- 1. ping：最小的来回。响应里的 pid 必须是本进程 —— 管道名里带 pid，答错就说明这条
       连接落到了别的端点上。 ---- */
    CHECK(send_frame(pipe, IPC_VERSION, IPC_OP_PING, 0x1234u));
    CHECK(recv_frame(pipe, &frame));
    CHECK(frame.version == IPC_VERSION);
    CHECK(frame.op == IPC_OP_PING);
    CHECK(frame.request_id == 0x1234u); /* 请求号要原样回去：并发请求靠它对答案 */
    CHECK(strstr(frame.body, "\"ok\":true") != NULL);
    snprintf(want, sizeof want, "\"pid\":%lu", (unsigned long)GetCurrentProcessId());
    CHECK(strstr(frame.body, want) != NULL);

    /* ---- 2. status：点表快照。这里设施没启动过，所以 state 应是 absent、逐点全未装 ——
       形状对不上（缺字段、点表数组缺失）就说明响应体拼装坏了。 ---- */
    CHECK(send_frame(pipe, IPC_VERSION, IPC_OP_STATUS, 0x1235u));
    CHECK(recv_frame(pipe, &frame));
    CHECK(frame.op == IPC_OP_STATUS);
    CHECK(frame.request_id == 0x1235u);
    CHECK(strstr(frame.body, "\"ok\":true") != NULL);
    snprintf(want, sizeof want, "\"protocol_version\":%u", (unsigned)IPC_VERSION);
    CHECK(strstr(frame.body, want) != NULL);
    CHECK(strstr(frame.body, "\"state\":\"absent\"") != NULL);
    CHECK(strstr(frame.body, "\"points\":[") != NULL);

    /* ---- 3. 不再往后发：服务端对版本不匹配的响应帧是「发完就 DisconnectNamedPipe」，而
       断连会丢掉客户端还没读完的字节（实测：帧头读到了，body 读回 ERROR_PIPE_NOT_CONNECTED）。
       那是 `ipc.cc` 的现有行为，不归本步改 —— 所以那一条不写成这里的断言，只记在
       `tmp/step3-report.md` 的风险里。 ---- */
    CloseHandle(pipe);

    /* 不调 ipc_stop：它按 `ipc.hh` 的说明不打断阻塞在 ConnectNamedPipe 的线程，关掉 g_pipe 只会让
       那条线程在已失效的句柄上再 CloseHandle 一次（可能撞上被回收的句柄编号）。判据已经落定，
       测试进程退出即结束。 */
    if (g_failures != 0) {
        fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    printf("ipc_protocol_test: ok\n");
    return 0;
}
