/* 固定容量的记录环：hook 回调里唯一能用的写入通道。
 *
 * 为什么要有它：回调内不能落盘、不能等 IPC（设计 §6.4 / §6.5），只能把「已经拷贝好的
 * 定长前缀」塞进一块预先分配好的内存，由外部读方带走。所以这里只有机制：容量固定、
 * 内存有界、满环丢最旧、seq 由本层发号。载荷是**不透明字节** —— 字段怎么解释
 * （target、phase、args、result）归 agent，forward 不认识。
 *
 * 线程：写方是游戏线程（可能多个），读方是 IPC 线程。
 *   - 写方自旋**有上限**，抢不到就丢这一条并计数：持锁的线程可能已被暂停，写方等下去
 *     等于把游戏线程一起拖住；
 *   - 读方可以等（它在 IPC 线程上），所以一直自旋到拿到锁 —— 返回值里没有「忙」这一档。
 *   两边都只持有一次 memcpy 的时间：临界区没有分配、IO、回调。读方一次读多少条由调用方
 *   定（批量归 agent），别把整环当一次读。
 */
#ifndef FORWARD_RING_H
#define FORWARD_RING_H

#include <stddef.h>
#include <stdint.h>

typedef struct forward_ring forward_ring;

/* 一条记录。载荷不在结构里：读出的第 i 条载荷固定占 `slot_size` 字节，紧跟在前一条后面。 */
typedef struct {
    uint64_t seq;   /* 1 起、单调递增，由 forward_ring_write 发号 */
    size_t len;     /* 实际存进环的载荷字节数（<= slot_size），后面那段是上一次的残留 */
    int truncated;  /* 1 = 载荷超 slot_size，尾部已截掉 */
} forward_ring_entry;

typedef struct {
    size_t capacity;     /* 条数上限（创建时定死） */
    size_t slot_size;    /* 每条载荷的字节上限（创建时定死） */
    size_t count;        /* 当前条数 */
    uint64_t first_seq;  /* 环内最旧一条的 seq；0 = 空环 */
    uint64_t last_seq;   /* 环内最新一条的 seq；0 = 空环；非空时 count == last_seq - first_seq + 1 */
    uint64_t dropped;    /* 没进环的条数：满环挤掉最旧 + 抢锁失败丢弃 */
    uint64_t truncated;  /* 载荷被截断的条数 */
} forward_ring_stats;

/* 容量与每条载荷上限创建时定死，之后不改；内存一次分配完（capacity * slot_size 字节）。
   参数为 0 或乘积溢出返回 NULL。 */
forward_ring* forward_ring_create(size_t capacity, size_t slot_size);
void forward_ring_destroy(forward_ring* ring);

/* 写入一条：满环时挤掉最旧一条（先丢最旧，先读到的永远是最早的）。返回该条的 seq（1 起）；
   返回 0 = 参数非法或抢锁失败 —— 后者这条根本没进环，只记进 dropped，**不占号**
   （所以 seq 没有空洞，环内窗口连续）。`len == 0` 合法（payload 可以是 NULL）。 */
uint64_t forward_ring_write(forward_ring* ring, const void* payload, size_t len);

/* 拷出一份快照：从最旧一条开始，最多 `max_entries` 条，**不消费**环里的东西。
   载荷按 `slot_size` 一条连续写入 `payload`（至少 max_entries * slot_size 字节）。
   返回实际拷贝条数（0 = 空环或参数非法）。调用方拿自己的读取游标跟 stats.first_seq 比，
   就能算出中间漏了哪些 seq。 */
size_t forward_ring_read(forward_ring* ring, forward_ring_entry* entries, void* payload,
                         size_t max_entries);

/* 计数与边界；out 先清零，参数为空时保持清零。 */
void forward_ring_status(forward_ring* ring, forward_ring_stats* out);

#endif
