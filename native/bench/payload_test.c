#include "payload.h"

#include <assert.h>
#include <string.h>

int main(void) {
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
    return 0;
}
