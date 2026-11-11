#include "pump.h"

#include <windows.h>

#define PUMP_CAPACITY 64
#define PUMP_STALL_MS AGENT_PUMP_STALL_MS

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
/* 判据写 `> 0` 而不是 `== 0`：leave 比 enter 多一次时计数会变负，那种情况该放行，不该让泵永久停摆 */
static volatile LONG g_gate;
static volatile LONG64 g_last_tick;

int agent_pump_init(void) {
    /* 不先记这个起点，「游戏停在菜单、泵从未被调用」会显示成「没停摆」 */
    g_last_tick = (LONG64)GetTickCount64();
    return 0;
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
    /* 每一帧都算 tick，闸门开着也算：停摆说的是「帧没来」，不是「这一帧没干活」 */
    InterlockedExchange64(&g_last_tick, (LONG64)GetTickCount64());
    if (InterlockedExchange(&g_in_tick, 1) != 0) return;
    InterlockedIncrement64(&g_ticks);
    pump_item item;
    int have = 0;
    /* 闸门开着时队列原样留着，等 preorder 返回后的下一帧再取 —— 不丢任务 */
    if (InterlockedCompareExchange(&g_gate, 0, 0) <= 0) {
        AcquireSRWLockExclusive(&g_lock);
        if (g_count != 0) {
            item = g_items[g_head];
            g_head = (g_head + 1) % PUMP_CAPACITY;
            g_count -= 1;
            have = 1;
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (have) item.fn(item.arg);
    InterlockedExchange(&g_in_tick, 0);
}

void agent_pump_gate_enter(void) { InterlockedIncrement(&g_gate); }

void agent_pump_gate_leave(void) { InterlockedDecrement(&g_gate); }

int agent_pump_stalled(void) {
    LONG64 last = InterlockedCompareExchange64(&g_last_tick, 0, 0);
    if (last == 0) return 0;
    ULONGLONG now = GetTickCount64();
    if (now <= (ULONGLONG)last) return 0;
    return (now - (ULONGLONG)last) > PUMP_STALL_MS ? 1 : 0;
}

uint64_t agent_pump_ticks(void) { return (uint64_t)g_ticks; }

size_t agent_pump_queued(void) {
    AcquireSRWLockShared(&g_lock);
    size_t n = g_count;
    ReleaseSRWLockShared(&g_lock);
    return n;
}
