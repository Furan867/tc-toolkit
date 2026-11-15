#include "core_runtime.hh"

#include <windows.h>

/* 0 = 还没取到。调用层靠它区分「主线程自己调」和「别的线程投队列」：判成前者就绕队列同步执行，
   判成后者就是主线程自等。 */
static volatile LONG g_main_tid;

/* 在途 = 未返回的 handler + 还没跑完的 post。归零是 stop 延迟的唯一判据，所以这里只记数，
   不去猜「谁在等」。 */
static volatile LONG g_product_busy[TC_PRODUCT_BUSY_SLOTS];

unsigned long agent_pump_main_tid(void) {
    return (unsigned long)InterlockedCompareExchange(&g_main_tid, 0, 0);
}

void agent_pump_set_main_tid(unsigned long tid) {
    InterlockedExchange(&g_main_tid, (LONG)tid);
}

void tc_product_busy_enter(unsigned product_index) {
    if (product_index >= TC_PRODUCT_BUSY_SLOTS) return;
    InterlockedIncrement(&g_product_busy[product_index]);
}

void tc_product_busy_leave(unsigned product_index) {
    if (product_index >= TC_PRODUCT_BUSY_SLOTS) return;
    /* 多减一次不能让在途变负：负值转 unsigned 会把「没人碰」看成「永远有人碰」，stop 就再也不来 */
    if (InterlockedDecrement(&g_product_busy[product_index]) < 0)
        InterlockedIncrement(&g_product_busy[product_index]);
}

unsigned tc_product_busy(unsigned product_index) {
    if (product_index >= TC_PRODUCT_BUSY_SLOTS) return 0;
    LONG n = InterlockedCompareExchange(&g_product_busy[product_index], 0, 0);
    return n > 0 ? (unsigned)n : 0u;
}
