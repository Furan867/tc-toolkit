#include "capture.h"

#include "ring.h"

#include <windows.h>

#include <string.h>

#define CAPTURE_CAPACITY 4096
#define CAPTURE_SLOT sizeof(agent_capture_record)

static forward_ring* g_ring;

int agent_capture_init(void) {
    if (g_ring != NULL) return 0;
    g_ring = forward_ring_create(CAPTURE_CAPACITY, CAPTURE_SLOT);
    return g_ring == NULL ? 1 : 0;
}

void agent_capture_shutdown(void) {
    forward_ring_destroy(g_ring);
    g_ring = NULL;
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
