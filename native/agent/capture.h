/* 游戏内 hook 回调到记录环的桥：只把“谁、哪个 target、什么时候、哪个线程”写成定长记录。
 * 回调内不落盘；IPC 线程在 capture.read 时把快照写到 cfg 同目录的 capture.jsonl。 */
#ifndef AGENT_CAPTURE_H
#define AGENT_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t qpc;
    uint32_t tid;
    uint32_t target_index;
    uint64_t reserved;
} agent_capture_entry;

/* 创建固定容量 ring；失败不影响 agent 启动，capture 计数为 0。 */
int agent_capture_init(const char* cfg);
void agent_capture_shutdown(void);

/* hook 回调里调用：不阻塞、不分配；ring 满/抢锁失败由 ring 计数。 */
void agent_capture_record(uint32_t target_index);

/* 读取一份快照；返回条数。 */
size_t agent_capture_read(agent_capture_entry* out, size_t max_entries);

/* first/last/dropped 等；参数为空时清零。 */
void agent_capture_stats(uint64_t* first_seq, uint64_t* last_seq, uint64_t* dropped,
                         uint64_t* truncated);

/* 把当前 ring 快照写成 cfg 同目录的 capture.jsonl（截断重写）；只在 IPC 线程调用。 */
void agent_capture_flush(void);

#endif
