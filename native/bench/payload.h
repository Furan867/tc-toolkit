#ifndef TC_BENCH_PAYLOAD_H
#define TC_BENCH_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const unsigned char* data;
    size_t size;
} bench_bytes;

static inline bool bench_payload(const unsigned char* ptr, int64_t len,
                                 int64_t entry, bench_bytes* out) {
    if (ptr == NULL || len <= 8 || len > 64 * 1024 * 1024 ||
        entry < 0 || entry >= len - 8) return false;
    /* jit copies 8 more bytes than the compiler-owned buffer; the Nim padding
       is not part of the artifact and must not enter its identity. */
    *out = (bench_bytes){ptr + 8, (size_t)(len - 8)};
    return true;
}

/* 菜单延迟。GetTickCount64 开机 292 百万年才回绕，但 32 位截断在 24.8 天后就会翻转，
   所以接口与差值都固定成 64 位：截成 LONG 后 25 天的收据会变成负数而被下游拒掉。 */
#define BENCH_MENU_DELAY_MS 4000

static inline bool bench_menu_delay_elapsed(int64_t first_ms, int64_t now_ms) {
    return first_ms != 0 && now_ms - first_ms >= BENCH_MENU_DELAY_MS;
}

#endif
