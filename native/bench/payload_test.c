#include "payload.h"

#include <assert.h>
#include <string.h>

static void payload_identity(void) {
    const unsigned char storage[16] = {
        0x0c, 0, 0, 0, 0, 0, 0, 0,
        0x90, 0x90, 0x90, 0xc3, 0x12, 0x34, 0x56, 0x78,
    };
    const unsigned char code[] = {0x90, 0x90, 0x90, 0xc3};
    bench_bytes bytes;
    assert(bench_payload(storage, 12, 3, &bytes));
    assert(bytes.size == sizeof code);
    assert(memcmp(bytes.data, code, sizeof code) == 0);
    assert(!bench_payload(storage, 12, 4, &bytes));
    assert(!bench_payload(storage, 8, 0, &bytes));
    assert(!bench_payload(storage, -1, 0, &bytes));
    assert(!bench_payload(NULL, 12, 0, &bytes));
}

/* 开机 25 天：GetTickCount64 是 2160000000，截成有符号 32 位就是 -2134967296。
   探针的时间戳必须原样保留这个值，下游才不会被负数逼成「收据无效」。 */
static void menu_delay_after_25_days(void) {
    const int64_t twenty_five_days = 2160000000;
    assert(twenty_five_days > INT32_MAX);
    assert((int32_t)twenty_five_days < 0);
    const int64_t first = twenty_five_days;
    const int64_t now = twenty_five_days + BENCH_MENU_DELAY_MS;
    assert(bench_menu_delay_elapsed(first, now));
    assert(!bench_menu_delay_elapsed(first, now - 1));
    assert(!bench_menu_delay_elapsed(0, now));
}

static void menu_delay_across_int32_boundary(void) {
    const int64_t first = INT32_MAX - 5000;
    assert(!bench_menu_delay_elapsed(first, first + BENCH_MENU_DELAY_MS - 1));
    assert(bench_menu_delay_elapsed(first, first + BENCH_MENU_DELAY_MS));
    assert(bench_menu_delay_elapsed(first, INT32_MAX));
    assert(bench_menu_delay_elapsed(first, (int64_t)INT32_MAX + 1));
    /* 32 位有符号读法会把 first + 4000 之后判成负数差或反向差，两种都不是「刚够 4 秒」。 */
    assert((int32_t)((int64_t)INT32_MAX + 1) < (int32_t)first);
}

static void menu_delay_across_32_bit_wraparound(void) {
    const int64_t wrap = (int64_t)UINT32_MAX + 1;
    const int64_t first = wrap - 5000;
    assert(!bench_menu_delay_elapsed(first, first + BENCH_MENU_DELAY_MS - 1));
    assert(bench_menu_delay_elapsed(first, first + BENCH_MENU_DELAY_MS));
    assert(bench_menu_delay_elapsed(first, wrap));
    /* 32 位截断时 wrap 之后回到 0，差值反而变成负数，“刚过 4 秒”被当成“还没到”。 */
    assert((unsigned)first > (unsigned)wrap);
}

int main(void) {
    payload_identity();
    menu_delay_after_25_days();
    menu_delay_across_int32_boundary();
    menu_delay_across_32_bit_wraparound();
    return 0;
}
