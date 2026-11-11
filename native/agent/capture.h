/* 游戏内 hook 回调到记录环的桥：一次调用写成一条定长记录。
 *
 * 一次调用记 ENTRY/EXIT 两条：只有一条时「replace 改了行为」和「没改」在记录上长得一样。
 * 记录跑在游戏线程的回调里，所以只做栈上填结构 + 一次环写入（不分配、不落盘、不取锁 —— 环写
 * 方自旋有上限，见 ring.h）；落盘在 IPC 线程：capture.read 写 cfg 同目录的 capture.jsonl。 */
#ifndef AGENT_CAPTURE_H
#define AGENT_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "points.h" /* tc_point：argc / ret / copy_bytes 是记录宽度的唯一来源 */

#define AGENT_CAPTURE_ARGS_MAX (8 * TC_MAX_ARGS)

typedef enum {
    AGENT_CAPTURE_ENTRY = 0,
    AGENT_CAPTURE_EXIT  = 1,
} agent_capture_phase;

/* target_index 是哪个索引空间。现在只有点表一套，留着它是因为将来真出现第二套下标时，
 * 混着解释会把记录标成别人的名字。 */
typedef enum {
    AGENT_CAPTURE_TARGET_POINT = 0,
} agent_capture_target_source;

typedef struct {
    uint64_t      qpc;
    uint64_t      ret;
    uint32_t      tid;
    uint32_t      target_index;
    uint16_t      arg_bytes;
    uint8_t       phase;
    uint8_t       ret_width;     /* 0 = void，4 = int，8 = 指针 */
    uint8_t       truncated;
    uint8_t       target_source;
    uint8_t       reserved[2];   /* 让 args 从第 32 字节起：改这个就换了记录布局 */
    unsigned char args[AGENT_CAPTURE_ARGS_MAX];
} agent_capture_entry;

/* 创建固定容量 ring。0 = 环可用（重复调也回 0），1 = 建不出来 —— 失败不致命：agent 照常启动，
 * capture.read 只会拿到 0 条。 */
int agent_capture_init(const char* cfg);
void agent_capture_shutdown(void);

/* dispatch 在调 handler 之前记一条（参数从 param_block 拷，长度见 thunk_abi.h 合同 4）；
 * point 为 NULL 时只记表头。 */
void agent_capture_note_enter(uint32_t point_index, const tc_point* point,
                             const uint64_t* param_block);

/* dispatch 在 handler 返回之后记一条，ret 已按签名宽度取好（void 点记 0 且 ret_width = 0）。 */
void agent_capture_note_exit(uint32_t point_index, const tc_point* point, uint64_t ret);

/* 读取一份快照；返回条数。不消费环：同一份记录可以重复读。 */
size_t agent_capture_read(agent_capture_entry* out, size_t max_entries);

/* first/last/dropped 等；参数为空时该字段不动。truncated 是环载荷截断与参数前缀被 clamp 的
 * 合计。 */
void agent_capture_stats(uint64_t* first_seq, uint64_t* last_seq, uint64_t* dropped,
                         uint64_t* truncated);

/* 把当前 ring 快照写成 cfg 同目录的 capture.jsonl（截断重写）；只能在 IPC 线程调（会落盘）。 */
void agent_capture_flush(void);

#endif
