/* 固定容量记录环的实现。机制说明见 ring.h。 */
#include "ring.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* 写方自旋上限：够跨过一次 memcpy 的争用，够短到不会把游戏线程拖进毫秒级等待。
   超过就丢这一条 —— 写方在 hook 回调里，宁可少一条记录也不能卡住。 */
#define RING_WRITE_SPINS 1024

struct forward_ring {
    atomic_flag lock;
    size_t capacity;
    size_t slot_size;
    size_t head;        /* 最旧一条的槽位 */
    size_t count;
    uint64_t next_seq;  /* 下一条要分配的 seq；发号在锁内，所以 seq 没有空洞 */
    /* 抢锁失败的写方（没拿到锁）也要能计数，所以这一个计数是原子的；其余字段只在锁内动。 */
    _Atomic uint64_t dropped;
    uint64_t truncated;
    forward_ring_entry* entries; /* capacity 条 */
    unsigned char* payload;      /* capacity * slot_size */
};

/* 读方：一直等到拿到（它在 IPC 线程上，等得起）。 */
static void lock_wait(forward_ring* ring) {
    while (atomic_flag_test_and_set_explicit(&ring->lock, memory_order_acquire)) {
    }
}

/* 写方：有上限，返回 0 = 没拿到。 */
static int lock_try(forward_ring* ring) {
    for (unsigned spin = 0; spin < RING_WRITE_SPINS; ++spin) {
        if (!atomic_flag_test_and_set_explicit(&ring->lock, memory_order_acquire)) return 1;
    }
    return 0;
}

static void unlock(forward_ring* ring) {
    atomic_flag_clear_explicit(&ring->lock, memory_order_release);
}

forward_ring* forward_ring_create(size_t capacity, size_t slot_size) {
    if (capacity == 0 || slot_size == 0) return NULL;
    if (capacity > SIZE_MAX / slot_size) return NULL;
    forward_ring* ring = calloc(1, sizeof *ring);
    if (ring == NULL) return NULL;
    ring->entries = calloc(capacity, sizeof *ring->entries);
    ring->payload = calloc(capacity, slot_size);
    if (ring->entries == NULL || ring->payload == NULL) {
        forward_ring_destroy(ring);
        return NULL;
    }
    atomic_flag_clear_explicit(&ring->lock, memory_order_relaxed);
    atomic_init(&ring->dropped, 0);
    ring->capacity = capacity;
    ring->slot_size = slot_size;
    ring->next_seq = 1;
    return ring;
}

void forward_ring_destroy(forward_ring* ring) {
    if (ring == NULL) return;
    free(ring->entries);
    free(ring->payload);
    free(ring);
}

uint64_t forward_ring_write(forward_ring* ring, const void* payload, size_t len) {
    if (ring == NULL || (payload == NULL && len != 0)) return 0;
    if (!lock_try(ring)) {
        atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
        return 0;
    }

    size_t index;
    if (ring->count < ring->capacity) {
        index = (ring->head + ring->count) % ring->capacity;
        ring->count += 1;
    } else {
        index = ring->head;
        ring->head = (ring->head + 1) % ring->capacity;
        atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
    }

    int truncated = 0;
    if (len > ring->slot_size) {
        len = ring->slot_size;
        truncated = 1;
        ring->truncated += 1;
    }
    forward_ring_entry* entry = &ring->entries[index];
    entry->seq = ring->next_seq;
    entry->len = len;
    entry->truncated = truncated;
    if (len != 0) memcpy(ring->payload + index * ring->slot_size, payload, len);
    ring->next_seq += 1;

    const uint64_t seq = entry->seq;
    unlock(ring);
    return seq;
}

size_t forward_ring_read(forward_ring* ring, forward_ring_entry* entries, void* payload,
                         size_t max_entries) {
    if (ring == NULL || entries == NULL || payload == NULL || max_entries == 0) return 0;
    lock_wait(ring);
    size_t n = ring->count < max_entries ? ring->count : max_entries;
    for (size_t i = 0; i < n; ++i) {
        const size_t index = (ring->head + i) % ring->capacity;
        entries[i] = ring->entries[index];
        memcpy((unsigned char*)payload + i * ring->slot_size,
               ring->payload + index * ring->slot_size, ring->slot_size);
    }
    unlock(ring);
    return n;
}

void forward_ring_status(forward_ring* ring, forward_ring_stats* out) {
    if (out == NULL) return;
    memset(out, 0, sizeof *out);
    if (ring == NULL) return;
    lock_wait(ring);
    out->capacity = ring->capacity;
    out->slot_size = ring->slot_size;
    out->count = ring->count;
    if (ring->count != 0) {
        out->first_seq = ring->entries[ring->head].seq;
        out->last_seq = ring->next_seq - 1;
    }
    out->dropped = atomic_load_explicit(&ring->dropped, memory_order_relaxed);
    out->truncated = ring->truncated;
    unlock(ring);
}
