/* forward_ring 的离线判据：纯内存，不碰游戏、不装 hook。 */
#include "ring.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

static void check(int ok, const char* what, int line) {
    if (ok) return;
    fprintf(stderr, "FAIL line %d: %s\n", line, what);
    g_failures += 1;
}

#define CHECK(cond) check((cond) != 0, #cond, __LINE__)

/* 读一条记录（按第 i 条的槽位取载荷）。 */
static const unsigned char* slot(const unsigned char* payload, size_t slot_size, size_t i) {
    return payload + i * slot_size;
}

/* 正常读写：seq 连续、按最旧到最新读出、载荷逐字节相同。 */
static void test_write_read(void) {
    forward_ring* ring = forward_ring_create(4, 8);
    CHECK(ring != NULL);
    if (ring == NULL) return;

    CHECK(forward_ring_write(ring, "aaa", 3) == 1);
    CHECK(forward_ring_write(ring, "bbbb", 4) == 2);
    CHECK(forward_ring_write(ring, "cc", 2) == 3);

    forward_ring_stats st;
    forward_ring_status(ring, &st);
    CHECK(st.capacity == 4);
    CHECK(st.slot_size == 8);
    CHECK(st.count == 3);
    CHECK(st.first_seq == 1);
    CHECK(st.last_seq == 3);
    CHECK(st.dropped == 0);
    CHECK(st.truncated == 0);

    forward_ring_entry entries[4];
    unsigned char payload[4 * 8];
    CHECK(forward_ring_read(ring, entries, payload, 4) == 3);
    CHECK(entries[0].seq == 1 && entries[0].len == 3 && entries[0].truncated == 0);
    CHECK(entries[1].seq == 2 && entries[1].len == 4 && entries[1].truncated == 0);
    CHECK(entries[2].seq == 3 && entries[2].len == 2 && entries[2].truncated == 0);
    CHECK(memcmp(slot(payload, 8, 0), "aaa", 3) == 0);
    CHECK(memcmp(slot(payload, 8, 1), "bbbb", 4) == 0);
    CHECK(memcmp(slot(payload, 8, 2), "cc", 2) == 0);

    /* 部分读：从最旧一条开始，最多 max_entries 条，且不消费。 */
    CHECK(forward_ring_read(ring, entries, payload, 2) == 2);
    CHECK(entries[0].seq == 1 && entries[1].seq == 2);
    forward_ring_status(ring, &st);
    CHECK(st.count == 3);

    forward_ring_destroy(ring);
}

/* 满环：丢最旧，计数进 dropped，窗口始终是最近的 capacity 条。 */
static void test_full_drop_oldest(void) {
    forward_ring* ring = forward_ring_create(4, 4);
    CHECK(ring != NULL);
    if (ring == NULL) return;

    static const char* const records[] = {"r1", "r2", "r3", "r4", "r5", "r6"};
    for (size_t i = 0; i < sizeof records / sizeof records[0]; ++i) {
        CHECK(forward_ring_write(ring, records[i], strlen(records[i])) == i + 1);
    }

    forward_ring_stats st;
    forward_ring_status(ring, &st);
    CHECK(st.count == 4);
    CHECK(st.first_seq == 3);
    CHECK(st.last_seq == 6);
    CHECK(st.dropped == 2);
    CHECK(st.count == st.last_seq - st.first_seq + 1);

    forward_ring_entry entries[4];
    unsigned char payload[4 * 4];
    CHECK(forward_ring_read(ring, entries, payload, 4) == 4);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(entries[i].seq == 3 + i);
        CHECK(memcmp(slot(payload, 4, i), records[2 + i], 2) == 0);
    }

    forward_ring_destroy(ring);
}

/* gap：读方游标落在 first_seq 之前，就能算出中间漏了哪几条 seq。 */
static void test_gap_readable(void) {
    forward_ring* ring = forward_ring_create(4, 4);
    CHECK(ring != NULL);
    if (ring == NULL) return;

    forward_ring_entry entries[4];
    unsigned char payload[4 * 4];
    uint64_t cursor = 0;

    CHECK(forward_ring_write(ring, "g1", 2) == 1);
    CHECK(forward_ring_write(ring, "g2", 2) == 2);
    CHECK(forward_ring_read(ring, entries, payload, 4) == 2);
    cursor = entries[1].seq;
    CHECK(cursor == 2);

    for (int i = 3; i <= 8; ++i) CHECK(forward_ring_write(ring, "gx", 2) == (uint64_t)i);

    forward_ring_stats st;
    forward_ring_status(ring, &st);
    CHECK(st.count == 4);
    CHECK(st.first_seq == 5);
    /* 游标停在 2、环里最旧是 5 —— seq 3、4 两条在没被读走的时候被挤掉了。 */
    CHECK(st.first_seq - cursor - 1 == 2);
    CHECK(st.dropped >= st.first_seq - cursor - 1);

    CHECK(forward_ring_read(ring, entries, payload, 4) == 4);
    CHECK(entries[0].seq == st.first_seq);
    CHECK(entries[0].seq == cursor + 3);

    forward_ring_destroy(ring);
}

/* 载荷超 slot_size：截断并计数，len 是实际存进去的长度。 */
static void test_truncation(void) {
    forward_ring* ring = forward_ring_create(2, 4);
    CHECK(ring != NULL);
    if (ring == NULL) return;

    unsigned char big[8];
    memset(big, 'x', sizeof big);
    CHECK(forward_ring_write(ring, big, sizeof big) == 1);

    forward_ring_stats st;
    forward_ring_status(ring, &st);
    CHECK(st.truncated == 1);

    forward_ring_entry entries[2];
    unsigned char payload[2 * 4];
    CHECK(forward_ring_read(ring, entries, payload, 2) == 1);
    CHECK(entries[0].len == 4);
    CHECK(entries[0].truncated == 1);
    CHECK(memcmp(slot(payload, 4, 0), "xxxx", 4) == 0);

    /* 恰好等于上限不算截断。 */
    CHECK(forward_ring_write(ring, "abcd", 4) == 2);
    CHECK(forward_ring_read(ring, entries, payload, 2) == 2);
    CHECK(entries[1].truncated == 0 && entries[1].len == 4);

    forward_ring_destroy(ring);
}

/* 空环与非法参数：一律返回「没有」，不崩、不写。 */
static void test_empty_and_invalid(void) {
    forward_ring* ring = forward_ring_create(4, 8);
    CHECK(ring != NULL);
    if (ring == NULL) return;

    forward_ring_stats st;
    forward_ring_status(ring, &st);
    CHECK(st.count == 0 && st.first_seq == 0 && st.last_seq == 0);
    CHECK(st.dropped == 0 && st.truncated == 0);

    forward_ring_entry entries[4];
    unsigned char payload[4 * 8];
    CHECK(forward_ring_read(ring, entries, payload, 4) == 0);

    CHECK(forward_ring_read(NULL, entries, payload, 4) == 0);
    CHECK(forward_ring_read(ring, NULL, payload, 4) == 0);
    CHECK(forward_ring_read(ring, entries, NULL, 4) == 0);
    CHECK(forward_ring_read(ring, entries, payload, 0) == 0);

    CHECK(forward_ring_write(NULL, "x", 1) == 0);
    CHECK(forward_ring_write(ring, NULL, 1) == 0);
    CHECK(forward_ring_write(ring, NULL, 0) == 1); /* 空载荷合法 */
    forward_ring_status(ring, &st);
    CHECK(st.count == 1);

    CHECK(forward_ring_create(0, 8) == NULL);
    CHECK(forward_ring_create(4, 0) == NULL);
    CHECK(forward_ring_create(SIZE_MAX, SIZE_MAX) == NULL);

    forward_ring_status(ring, NULL);   /* 不崩 */
    forward_ring_status(NULL, &st);
    CHECK(st.count == 0 && st.first_seq == 0);
    forward_ring_destroy(NULL);

    forward_ring_destroy(ring);
}

int main(void) {
    test_write_read();
    test_full_drop_oldest();
    test_gap_readable();
    test_truncation();
    test_empty_and_invalid();
    if (g_failures != 0) {
        fprintf(stderr, "ring_test FAILED: %d\n", g_failures);
        return 1;
    }
    puts("ring_test OK");
    return 0;
}
