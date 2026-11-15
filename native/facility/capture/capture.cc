#include "capture/capture.hh"

/* 机制头（`hook.h` / `ring.h` / `forward.h`）保持 C：本步不转它们。C++ TU 里它们的声明必须落在
   `extern "C"` 里，否则链接期按修饰名找 `forward_*` —— 那是 undefined reference，不是类型错。 */
extern "C" {
#include "ring.h"
}

#include <windows.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define CAPTURE_CAPACITY 4096
#define CAPTURE_SLOT sizeof(agent_capture_entry)
#define CAPTURE_LINE 1024
#define CAPTURE_NAME "capture.jsonl"

static forward_ring* g_ring;
static char g_capture_path[MAX_PATH];
/* 用 Interlocked 而不是 C11 原子：与 pump.cc 一致，且回调路径上不需要 libatomic */
static volatile LONG64 g_args_clamped;

typedef char capture_slot_is_packed[
    sizeof(agent_capture_entry) == 32 + AGENT_CAPTURE_ARGS_MAX ? 1 : -1];

static void fill_header(agent_capture_entry* rec, int owner, uint32_t target_index,
                        agent_capture_target_source source, agent_capture_phase phase) {
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    memset(rec, 0, sizeof *rec);
    rec->qpc = (uint64_t)qpc.QuadPart;
    rec->tid = (uint32_t)GetCurrentThreadId();
    rec->target_index = target_index;
    rec->phase = (uint8_t)phase;
    rec->target_source = (uint8_t)source;
    rec->product = (int16_t)owner;
}

/* <cfg 目录>/capture.jsonl：cfg_path 是 `<cfg 目录>/<某个文件>`，只取目录名，不猜 tmp/。
   拼完再规范成绝对路径——IPC 侧把它报给人看时要能直接拿去开。 */
static void resolve_path(const char* cfg_path) {
    const char* sep = strrchr(cfg_path, '\\');
    const char* fwd = strrchr(cfg_path, '/');
    if (fwd != NULL && (sep == NULL || fwd > sep)) sep = fwd;
    size_t dir_len = sep != NULL ? (size_t)(sep - cfg_path) + 1u : 0u;
    size_t name_len = sizeof CAPTURE_NAME; /* 含 NUL */
    if (dir_len + name_len > sizeof g_capture_path) return;
    char joined[MAX_PATH];
    memcpy(joined, cfg_path, dir_len);
    memcpy(joined + dir_len, CAPTURE_NAME, name_len);
    DWORD n = GetFullPathNameA(joined, (DWORD)sizeof g_capture_path, g_capture_path, NULL);
    if (n == 0 || (size_t)n >= sizeof g_capture_path) g_capture_path[0] = '\0';
}

static uint8_t ret_width_of(const tc_sig* sig) {
    if (sig == NULL || sig->ret == TC_VOID) return 0;
    return sig->ret == TC_PTR ? 8 : 4;
}

int agent_capture_init(const char* cfg_path) {
    if (g_ring != NULL) return 0;
    g_ring = forward_ring_create(CAPTURE_CAPACITY, CAPTURE_SLOT);
    InterlockedExchange64(&g_args_clamped, 0);
    g_capture_path[0] = '\0';
    if (cfg_path != NULL && cfg_path[0] != '\0') resolve_path(cfg_path);
    return g_ring == NULL ? 1 : 0;
}

void agent_capture_shutdown(void) {
    forward_ring_destroy(g_ring);
    g_ring = NULL;
    g_capture_path[0] = '\0';
}

void agent_capture_note_enter(int owner, uint32_t point_index, const tc_point* point,
                              const uint64_t* param_block) {
    if (g_ring == NULL) return;
    agent_capture_entry rec;
    fill_header(&rec, owner, point_index, AGENT_CAPTURE_TARGET_POINT, AGENT_CAPTURE_ENTRY);
    if (point != NULL && point->sig != NULL && param_block != NULL) {
        /* 上限是 min(copy_bytes, 8*argc)：copy_bytes 是生成器手写的值、可能写大，照它拷就读到 param_block 末尾之外 */
        size_t block_bytes = (size_t)point->sig->argc * 8u;
        size_t declared = (size_t)point->copy_bytes;
        size_t copied = declared < block_bytes ? declared : block_bytes;
        if (copied > AGENT_CAPTURE_ARGS_MAX) copied = AGENT_CAPTURE_ARGS_MAX;
        if (declared > copied) {
            rec.truncated = 1;
            InterlockedIncrement64(&g_args_clamped);
        }
        memcpy(rec.args, param_block, copied);
        rec.arg_bytes = (uint16_t)copied;
    }
    (void)forward_ring_write(g_ring, &rec, sizeof rec);
}

void agent_capture_note_exit(int owner, uint32_t point_index, const tc_point* point,
                             uint64_t ret) {
    if (g_ring == NULL) return;
    agent_capture_entry rec;
    fill_header(&rec, owner, point_index, AGENT_CAPTURE_TARGET_POINT, AGENT_CAPTURE_EXIT);
    uint8_t width = ret_width_of(point != NULL ? point->sig : NULL);
    rec.ret_width = width;
    /* void 点记 0 且 ret_width = 0：落盘写 null，别拿 0 冒充真返回值 */
    if (width == 8) rec.ret = ret;
    else if (width == 4) rec.ret = ret & UINT64_C(0xffffffff);
    (void)forward_ring_write(g_ring, &rec, sizeof rec);
}

size_t agent_capture_read(agent_capture_entry* out, size_t max_entries) {
    if (g_ring == NULL || out == NULL || max_entries == 0) return 0;
    forward_ring_entry* entries = (forward_ring_entry*)HeapAlloc(
        GetProcessHeap(), 0, max_entries * sizeof *entries);
    unsigned char* payload = (unsigned char*)HeapAlloc(
        GetProcessHeap(), 0, max_entries * CAPTURE_SLOT);
    size_t n = 0;
    if (entries != NULL && payload != NULL) {
        n = forward_ring_read(g_ring, entries, payload, max_entries);
        for (size_t i = 0; i < n; ++i) {
            memcpy(&out[i], payload + i * CAPTURE_SLOT, sizeof out[i]);
        }
    }
    if (entries != NULL) HeapFree(GetProcessHeap(), 0, entries);
    if (payload != NULL) HeapFree(GetProcessHeap(), 0, payload);
    return n;
}

void agent_capture_stats(uint64_t* first_seq, uint64_t* last_seq, uint64_t* dropped,
                         uint64_t* truncated) {
    forward_ring_stats st;
    forward_ring_status(g_ring, &st);
    if (first_seq != NULL) *first_seq = st.first_seq;
    if (last_seq != NULL) *last_seq = st.last_seq;
    if (dropped != NULL) *dropped = st.dropped;
    if (truncated != NULL)
        *truncated = st.truncated + (uint64_t)InterlockedCompareExchange64(&g_args_clamped, 0, 0);
}

static int append(char* line, size_t cap, size_t* used, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(line + *used, cap - *used, fmt, ap);
    va_end(ap);
    if (w <= 0 || (size_t)w >= cap - *used) return 0;
    *used += (size_t)w;
    return 1;
}

static const char* record_alias(const agent_capture_entry* rec) {
    if (rec->target_index < k_points_count) return k_points[rec->target_index].alias;
    return "unknown";
}

static int format_record(char* line, size_t cap, uint64_t seq, const agent_capture_entry* rec) {
    size_t used = 0;
    if (!append(line, cap, &used,
                "{\"seq\":%llu,\"tid\":%lu,\"qpc\":%llu,\"target\":\"%s\",\"phase\":\"%s\","
                "\"args\":[",
                (unsigned long long)seq, (unsigned long)rec->tid, (unsigned long long)rec->qpc,
                record_alias(rec),
                rec->phase == (uint8_t)AGENT_CAPTURE_EXIT ? "exit" : "entry"))
        return 0;
    for (size_t off = 0; off < rec->arg_bytes; off += 8) {
        size_t take = rec->arg_bytes - off;
        if (take > 8) take = 8;
        unsigned long long v = 0;
        memcpy(&v, rec->args + off, take);
        if (!append(line, cap, &used, "%s\"0x%llx\"", off == 0 ? "" : ",", v)) return 0;
    }
    if (!append(line, cap, &used, "],\"result\":")) return 0;
    int ok = rec->ret_width == 0 ? append(line, cap, &used, "null")
                                 : append(line, cap, &used, "%llu",
                                          (unsigned long long)rec->ret);
    if (!ok) return 0;
    return append(line, cap, &used, ",\"truncated\":%s}\n",
                  rec->truncated != 0 ? "true" : "false");
}

int agent_capture_flush(void) {
    if (g_ring == NULL) {
        SetLastError(ERROR_INVALID_HANDLE);
        return (int)ERROR_INVALID_HANDLE;
    }
    if (g_capture_path[0] == '\0') {
        SetLastError(ERROR_PATH_NOT_FOUND);
        return (int)ERROR_PATH_NOT_FOUND;
    }
    uint64_t first_seq = 0;
    uint64_t last_seq = 0;
    agent_capture_stats(&first_seq, &last_seq, NULL, NULL);
    size_t count = last_seq >= first_seq && first_seq != 0 ? (size_t)(last_seq - first_seq + 1) : 0;
    if (count > CAPTURE_CAPACITY) count = CAPTURE_CAPACITY;

    /* 一条记录 160 字节，整环 640KB：别放栈上（ipc 线程的栈没这么大） */
    agent_capture_entry* entries = count == 0 ? NULL
        : (agent_capture_entry*)HeapAlloc(GetProcessHeap(), 0, count * sizeof *entries);
    if (count != 0 && entries == NULL) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return (int)ERROR_NOT_ENOUGH_MEMORY;
    }
    size_t n = count == 0 ? 0 : agent_capture_read(entries, count);

    /* CREATE_ALWAYS 而不是 OPEN_ALWAYS：整环截断重写，上一轮的记录一条都不留 */
    HANDLE file = CreateFileA(g_capture_path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (entries != NULL) HeapFree(GetProcessHeap(), 0, entries);
        return (int)err;
    }
    char line[CAPTURE_LINE];
    for (size_t i = 0; i < n; ++i) {
        if (!format_record(line, sizeof line, first_seq + i, &entries[i])) continue;
        DWORD wrote = 0;
        (void)WriteFile(file, line, (DWORD)strlen(line), &wrote, NULL);
    }
    CloseHandle(file);
    if (entries != NULL) HeapFree(GetProcessHeap(), 0, entries);
    return 0;
}

const char* agent_capture_path(void) {
    return g_capture_path[0] == '\0' ? NULL : g_capture_path;
}
