#include "capture.h"

#include "profile.h"
#include "ring.h"

#include <windows.h>

#include <stdio.h>
#include <string.h>

#define CAPTURE_CAPACITY 4096
#define CAPTURE_SLOT sizeof(agent_capture_entry)

static forward_ring* g_ring;
static char g_capture_path[MAX_PATH];

int agent_capture_init(const char* cfg) {
    if (g_ring != NULL) return 0;
    g_ring = forward_ring_create(CAPTURE_CAPACITY, CAPTURE_SLOT);
    g_capture_path[0] = '\0';
    if (cfg != NULL && cfg[0] != '\0') {
        const char* slash = strrchr(cfg, '\\');
        if (slash != NULL) {
            size_t dir_len = (size_t)(slash - cfg) + 1;
            if (dir_len + sizeof "capture.jsonl" <= sizeof g_capture_path) {
                memcpy(g_capture_path, cfg, dir_len);
                memcpy(g_capture_path + dir_len, "capture.jsonl", sizeof "capture.jsonl");
            }
        }
    }
    return g_ring == NULL ? 1 : 0;
}

void agent_capture_shutdown(void) {
    forward_ring_destroy(g_ring);
    g_ring = NULL;
    g_capture_path[0] = '\0';
}

void agent_capture_record(uint32_t target_index) {
    if (g_ring == NULL) return;
    agent_capture_entry rec;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    rec.qpc = (uint64_t)qpc.QuadPart;
    rec.tid = (uint32_t)GetCurrentThreadId();
    rec.target_index = target_index;
    rec.reserved = 0;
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
    if (truncated != NULL) *truncated = st.truncated;
}

void agent_capture_flush(void) {
    if (g_ring == NULL || g_capture_path[0] == '\0') return;
    agent_capture_entry entries[CAPTURE_CAPACITY];
    size_t n = agent_capture_read(entries, CAPTURE_CAPACITY);
    uint64_t first_seq = 0;
    agent_capture_stats(&first_seq, NULL, NULL, NULL);
    HANDLE file = CreateFileA(g_capture_path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    const agent_profile* profile = agent_profile_current();
    for (size_t i = 0; i < n; ++i) {
        const char* name = "unknown";
        if (profile != NULL && entries[i].target_index < profile->target_count)
            name = profile->targets[entries[i].target_index].name;
        char line[256];
        int len = snprintf(line, sizeof line,
                           "{\"seq\":%llu,\"tid\":%lu,\"qpc\":%llu,"
                           "\"target\":\"%s\",\"phase\":\"entry\","
                           "\"args\":[],\"result\":null,\"truncated\":false}\n",
                           (unsigned long long)(first_seq + i), (unsigned long)entries[i].tid,
                           (unsigned long long)entries[i].qpc, name);
        if (len <= 0 || (size_t)len >= sizeof line) continue;
        DWORD wrote = 0;
        (void)WriteFile(file, line, (DWORD)len, &wrote, NULL);
    }
    CloseHandle(file);
}
