#include "pump.h"

#include <windows.h>

#define PUMP_CAPACITY 64

typedef struct {
    agent_pump_task fn;
    void* arg;
} pump_item;

static SRWLOCK g_lock = SRWLOCK_INIT;
static pump_item g_items[PUMP_CAPACITY];
static size_t g_head;
static size_t g_count;
static volatile LONG64 g_ticks;
static volatile LONG g_in_tick;

int agent_pump_init(void) {
    return 0; /* 静态队列，无分配 */
}

int agent_pump_post(agent_pump_task fn, void* arg) {
    if (fn == NULL) return 0;
    AcquireSRWLockExclusive(&g_lock);
    int ok = 0;
    if (g_count < PUMP_CAPACITY) {
        size_t tail = (g_head + g_count) % PUMP_CAPACITY;
        g_items[tail].fn = fn;
        g_items[tail].arg = arg;
        g_count += 1;
        ok = 1;
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

void agent_pump_tick(void) {
    if (InterlockedExchange(&g_in_tick, 1) != 0) return;
    InterlockedIncrement64(&g_ticks);
    pump_item item;
    int have = 0;
    AcquireSRWLockExclusive(&g_lock);
    if (g_count != 0) {
        item = g_items[g_head];
        g_head = (g_head + 1) % PUMP_CAPACITY;
        g_count -= 1;
        have = 1;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (have) item.fn(item.arg);
    InterlockedExchange(&g_in_tick, 0);
}

uint64_t agent_pump_ticks(void) { return (uint64_t)g_ticks; }

size_t agent_pump_queued(void) {
    AcquireSRWLockShared(&g_lock);
    size_t n = g_count;
    ReleaseSRWLockShared(&g_lock);
    return n;
}
