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

#endif
