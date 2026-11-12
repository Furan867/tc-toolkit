#include "pump.h"

#include "facility.h" /* TC_ERR_QUEUE_FULL：pump.h 的返回值就是这一档 */

#include <windows.h>

#define PUMP_CAPACITY   64
#define WORKER_CAPACITY 64

/* 在途计数只有产品索引这几格；`TC_OWNER_FACILITY` 之类的负数进来要当越界忽略，不能拿它索引 */
#define PRODUCT_BUSY_SLOTS 8u

typedef struct {
    agent_pump_task fn;
    void* arg;
} pump_item;

/* 两条队列各一把锁、各一个数组：pump 的任务要在游戏主线程跑，worker 的在后台串行跑。
   共用一条队列会让一个写文件的任务挡在下一帧前面。 */
static SRWLOCK   g_pump_lock = SRWLOCK_INIT;
static pump_item g_pump_items[PUMP_CAPACITY];
static size_t    g_pump_head;
static size_t    g_pump_count;
static volatile LONG64 g_ticks;
/* 重入保护：tick 里跑的任务可能又触发一次 tick（任务里调了会拨帧的游戏函数） */
static volatile LONG   g_in_tick;
static volatile LONG64 g_last_tick;

static SRWLOCK   g_worker_lock = SRWLOCK_INIT;
static pump_item g_worker_items[WORKER_CAPACITY];
static size_t    g_worker_head;
static size_t    g_worker_count;
static HANDLE    g_worker_wake;   /* 自动重置；只在锁里 Set */
static HANDLE    g_worker_thread; /* NULL = worker 没起来 */
static volatile LONG g_worker_stop;

/* 0 = 还没取到。call.c 靠它区分「主线程自己调」和「别的线程投队列」：判成前者就绕队列同步执行，
   判成后者就是主线程自等。 */
static volatile LONG g_main_tid;

/* 在途 = 未返回的 handler + 还没跑完的 post。归零是 stop 延迟的唯一判据，所以这里只记数，
   不去猜「谁在等」。 */
static volatile LONG g_product_busy[PRODUCT_BUSY_SLOTS];

static int worker_pop(pump_item* out) {
    int have = 0;
    AcquireSRWLockExclusive(&g_worker_lock);
    if (g_worker_count != 0) {
        *out = g_worker_items[g_worker_head];
        g_worker_head = (g_worker_head + 1) % WORKER_CAPACITY;
        g_worker_count -= 1;
        have = 1;
    }
    ReleaseSRWLockExclusive(&g_worker_lock);
    return have;
}

static DWORD WINAPI worker_main(LPVOID unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(g_worker_wake, INFINITE);
        /* 一次醒来把队列空干：事件是自动重置的，投三次只留一次信号，按「醒来一次跑一个」会漏任务 */
        pump_item item;
        while (worker_pop(&item)) item.fn(item.arg);
        if (InterlockedCompareExchange(&g_worker_stop, 0, 0) != 0) break;
    }
    return 0;
}

int agent_pump_init(void) {
    /* 不先记这个起点，「游戏停在菜单、泵从未被调用」会显示成「没停摆」 */
    InterlockedExchange64(&g_last_tick, (LONG64)GetTickCount64());
    /* 重复 init 不再起第二条线程：两条线程抢同一队列，任务顺序就散了 */
    if (g_worker_thread != NULL) return 0;

    HANDLE wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (wake == NULL) return 1;
    HANDLE thread = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
    if (thread == NULL) {
        CloseHandle(wake);
        return 1;
    }
    g_worker_wake = wake;
    g_worker_thread = thread;
    /* shutdown 之后又 init（进程内重启设施）不能让上一轮的 stop 位把新队列焊死 */
    InterlockedExchange(&g_worker_stop, 0);
    return 0;
}

void agent_pump_shutdown(void) {
    if (g_worker_thread == NULL) return;
    /* 先置 stop 再唤醒：post 在锁里查 stop，所以唤醒之后不会再有新任务进来；
       worker 醒来先空干队列再退出，已受理的任务不会没人跑 */
    InterlockedExchange(&g_worker_stop, 1);
    AcquireSRWLockExclusive(&g_worker_lock);
    SetEvent(g_worker_wake);
    ReleaseSRWLockExclusive(&g_worker_lock);
    WaitForSingleObject(g_worker_thread, 5000);
    CloseHandle(g_worker_thread);
    g_worker_thread = NULL;
    CloseHandle(g_worker_wake);
    g_worker_wake = NULL;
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

int agent_worker_post(agent_pump_task fn, void* arg) {
    if (fn == NULL) return 0;
    AcquireSRWLockExclusive(&g_worker_lock);
    /* worker 没起来 / 已 shutdown 都算「这条队列收不下」：投递方拿到非 0 才知道要自己释放 arg */
    int ok = TC_ERR_QUEUE_FULL;
    if (g_worker_wake != NULL && g_worker_stop == 0 && g_worker_count < WORKER_CAPACITY) {
        size_t tail = (g_worker_head + g_worker_count) % WORKER_CAPACITY;
        g_worker_items[tail].fn = fn;
        g_worker_items[tail].arg = arg;
        g_worker_count += 1;
        SetEvent(g_worker_wake);
        ok = 0;
    }
    ReleaseSRWLockExclusive(&g_worker_lock);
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

unsigned long agent_pump_main_tid(void) {
    return (unsigned long)InterlockedCompareExchange(&g_main_tid, 0, 0);
}

void agent_pump_set_main_tid(unsigned long tid) {
    InterlockedExchange(&g_main_tid, (LONG)tid);
}

void tc_product_busy_enter(unsigned product_index) {
    if (product_index >= PRODUCT_BUSY_SLOTS) return;
    InterlockedIncrement(&g_product_busy[product_index]);
}

void tc_product_busy_leave(unsigned product_index) {
    if (product_index >= PRODUCT_BUSY_SLOTS) return;
    /* 多减一次不能让在途变负：负值转 unsigned 会把「没人碰」看成「永远有人碰」，stop 就再也不来 */
    if (InterlockedDecrement(&g_product_busy[product_index]) < 0)
        InterlockedIncrement(&g_product_busy[product_index]);
}

unsigned tc_product_busy(unsigned product_index) {
    if (product_index >= PRODUCT_BUSY_SLOTS) return 0;
    LONG n = InterlockedCompareExchange(&g_product_busy[product_index], 0, 0);
    return n > 0 ? (unsigned)n : 0u;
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

size_t agent_worker_queued(void) {
    AcquireSRWLockShared(&g_worker_lock);
    size_t n = g_worker_count;
    ReleaseSRWLockShared(&g_worker_lock);
    return n;
}
