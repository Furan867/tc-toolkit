#include "pump.h"

#include <windows.h>

#define PUMP_CAPACITY 64
/* 阈值定义在 pump.h（call.c 的分片等待也用同一个数）；这里留个别名，别在两个文件写两个 500。 */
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
/* 在途闸门：>0 = 有 preorder 还没返回，pump 只排队不消费。
   判据写 `> 0` 而不是 `== 0`：leave 比 enter 多一次（早退路径漏配对）时计数会变负，
   按 `== 0` 判就永远不开门 —— 那种情况该放行，不该让泵永久停摆。 */
static volatile LONG g_gate;
/* 最后一次 tick 的 GetTickCount64；0 = 从未 tick。用 0 当哨兵是因为它数的是**开机以来**
   的毫秒数，游戏进程不可能在开机头十几毫秒内就跑起来。 */
static volatile LONG64 g_last_tick;

int agent_pump_init(void) {
    /* 起点也记成「刚 tick 过」：init 之后 500 ms 内还没 tick 就算停摆（§6.3）。
       不这样做的话，「游戏停在菜单、泵从未被调用」在 status 里显示成「没停摆」，
       call 只能拿到泛化 timeout —— 那正是 §6.3 要避免的。真机实测过这一支：
       菜单里 `pump_ticks=0`、`pump_stalled=false`，而 `call sim_do` 超时。 */
    g_last_tick = (LONG64)GetTickCount64();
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
    /* 每一帧都算 tick，闸门开着也算：停摆说的是「帧没来」，不是「这一帧没干活」。 */
    InterlockedExchange64(&g_last_tick, (LONG64)GetTickCount64());
    if (InterlockedExchange(&g_in_tick, 1) != 0) return;
    InterlockedIncrement64(&g_ticks);
    pump_item item;
    int have = 0;
    /* 闸门开着 = preorder 正卡在游戏调用里（§6.3），这时消费队列会把它插进 preorder 的
       中途。队列原样留着，等 preorder 返回后的下一帧再取 —— 不丢任务。 */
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
    if (last == 0) return 0; /* 从未 tick：谈不上「连续多久没 tick」 */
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
