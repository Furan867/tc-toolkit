#include "worker/worker.hh"

#include "facility.h" /* TC_ERR_QUEUE_FULL：post 的返回值就是这一档 */

#include <windows.h>

#define WORKER_CAPACITY 64

typedef struct {
    agent_pump_task fn;
    void* arg;
} worker_item;

static SRWLOCK   g_worker_lock = SRWLOCK_INIT;
static worker_item g_worker_items[WORKER_CAPACITY];
static size_t    g_worker_head;
static size_t    g_worker_count;
static HANDLE    g_worker_wake;   /* 自动重置；只在锁里 Set */
static HANDLE    g_worker_thread; /* NULL = worker 没起来 */
static volatile LONG g_worker_stop;

static int worker_pop(worker_item* out) {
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
        worker_item item;
        while (worker_pop(&item)) item.fn(item.arg);
        if (InterlockedCompareExchange(&g_worker_stop, 0, 0) != 0) break;
    }
    return 0;
}

int agent_worker_init(void) {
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

void agent_worker_shutdown(void) {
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

size_t agent_worker_queued(void) {
    AcquireSRWLockShared(&g_worker_lock);
    size_t n = g_worker_count;
    ReleaseSRWLockShared(&g_worker_lock);
    return n;
}
