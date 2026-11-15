#include "invoke/pump.hh"

#include "facility.h" /* TC_ERR_QUEUE_FULL：pump.hh 的返回值就是这一档 */

#include <windows.h>

#define PUMP_CAPACITY 64

typedef struct {
    agent_pump_task fn;
    void* arg;
} pump_item;

/* pump 与 worker 各一把锁、各一个数组：pump 的任务要在游戏主线程跑，worker 的在后台串行跑。
   共用一条队列会让一个写文件的任务挡在下一帧前面。worker 那份在 `worker.cc`。 */
static SRWLOCK   g_pump_lock = SRWLOCK_INIT;
static pump_item g_pump_items[PUMP_CAPACITY];
static size_t    g_pump_head;
static size_t    g_pump_count;
static volatile LONG64 g_ticks;
/* 重入保护：tick 里跑的任务可能又触发一次 tick（任务里调了会拨帧的游戏函数） */
static volatile LONG   g_in_tick;
static volatile LONG64 g_last_tick;

void agent_pump_init(void) {
    InterlockedExchange64(&g_last_tick, (LONG64)GetTickCount64());
}

int agent_pump_post(agent_pump_task fn, void* arg) {
    if (fn == NULL) return 0;
    AcquireSRWLockExclusive(&g_pump_lock);
    int ok = TC_ERR_QUEUE_FULL;
    if (g_pump_count < PUMP_CAPACITY) {
        size_t tail = (g_pump_head + g_pump_count) % PUMP_CAPACITY;
        g_pump_items[tail].fn = fn;
        g_pump_items[tail].arg = arg;
        g_pump_count += 1;
        ok = 0;
    }
    ReleaseSRWLockExclusive(&g_pump_lock);
    return ok;
}

void agent_pump_tick(void) {
    /* 每一帧都算 tick：停摆说的是「帧没来」，不是「这一帧没干活」 */
    InterlockedExchange64(&g_last_tick, (LONG64)GetTickCount64());
    if (InterlockedExchange(&g_in_tick, 1) != 0) return;
    InterlockedIncrement64(&g_ticks);

    /* 一帧只取一个：取多少个都有限，但取一个能保证等待方最迟下一帧就看到自己的任务跑 */
    pump_item item;
    int have = 0;
    AcquireSRWLockExclusive(&g_pump_lock);
    if (g_pump_count != 0) {
        item = g_pump_items[g_pump_head];
        g_pump_head = (g_pump_head + 1) % PUMP_CAPACITY;
        g_pump_count -= 1;
        have = 1;
    }
    ReleaseSRWLockExclusive(&g_pump_lock);

    if (have) item.fn(item.arg);
    InterlockedExchange(&g_in_tick, 0);
}

int agent_pump_stalled(void) {
    LONG64 last = InterlockedCompareExchange64(&g_last_tick, 0, 0);
    if (last == 0) return 0;
    ULONGLONG now = GetTickCount64();
    if (now <= (ULONGLONG)last) return 0;
    return (now - (ULONGLONG)last) > (ULONGLONG)AGENT_PUMP_STALL_MS ? 1 : 0;
}

uint64_t agent_pump_ticks(void) { return (uint64_t)g_ticks; }

size_t agent_pump_queued(void) {
    AcquireSRWLockShared(&g_pump_lock);
    size_t n = g_pump_count;
    ReleaseSRWLockShared(&g_pump_lock);
    return n;
}
