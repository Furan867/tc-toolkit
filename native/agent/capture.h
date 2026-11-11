/* 游戏内 hook 回调到记录环的桥：把一次调用写成一条定长记录 —— 哪个点、哪个线程、
 * 什么时候、参数定长前缀、返回值。
 *
 * 一次调用记两条：handler 之前（ENTRY，参数是调用方给的、ret 还没产生）与 handler 之后
 * （EXIT，ret 是这次调用的最终返回值）。有前后两条才能证明 replace 没把行为改坏 —— 只有
 * 一条时「改了」和「没改」在记录上长得一样。
 *
 * 回调里只做栈上填结构 + 一次环写入：不分配、不落盘、不取锁（环写方自旋有上限，见 ring.h）。
 * IPC 线程在 capture.read 时把快照写到 cfg 同目录的 capture.jsonl。 */
#ifndef AGENT_CAPTURE_H
#define AGENT_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

#include "points.h" /* tc_point：argc / ret / copy_bytes 是记录宽度的唯一来源 */

/* 参数定长前缀的上限：8 字节一个槽 × 最大形参个数。记录不做变长。 */
#define AGENT_CAPTURE_ARGS_MAX (8 * TC_MAX_ARGS)

typedef enum {
    AGENT_CAPTURE_ENTRY = 0, /* handler 之前 */
    AGENT_CAPTURE_EXIT  = 1, /* handler 之后 */
} agent_capture_phase;

/* target_index 是哪个索引空间。目前只有点表一套（旧画像那套已删），留着这个枚举是为了
 * 让字段自释：将来真出现第二套下标时，混着解释就会把记录标成别人的名字。 */
typedef enum {
    AGENT_CAPTURE_TARGET_POINT = 0, /* 点表下标（k_points） */
} agent_capture_target_source;

typedef struct {
    uint64_t      qpc;           /* QueryPerformanceCounter，只用来排先后与测间隔 */
    uint64_t      ret;           /* 按 ret_width 取；ret_width == 0 时恒 0（void 无返回值） */
    uint32_t      tid;
    uint32_t      target_index;  /* 含义看 target_source */
    uint16_t      arg_bytes;     /* args 里有效字节数 = min(copy_bytes, 8*argc) */
    uint8_t       phase;         /* agent_capture_phase */
    uint8_t       ret_width;     /* 0 = void，4 = int，8 = 指针 */
    uint8_t       truncated;     /* 1 = copy_bytes 超过 8*argc，参数前缀没记全 */
    uint8_t       target_source; /* agent_capture_target_source */
    uint8_t       reserved[2];   /* 填满到 32 字节：args 从 32 起，整条 32 + ARGS_MAX */
    unsigned char args[AGENT_CAPTURE_ARGS_MAX]; /* param_block 的字节前缀，原样 */
} agent_capture_entry;

/* 创建固定容量 ring；失败不影响 agent 启动，capture 计数为 0。 */
int agent_capture_init(const char* cfg);
void agent_capture_shutdown(void);

/* dispatch 在调 handler 之前记一条：从 param_block 拷 min(copy_bytes, 8*argc) 字节。
 * param_block 是 thunk 搬好的实参块（长度 8*argc 字节，thunk_abi.h 合同 4）。
 * point 为 NULL 时只记表头（arg_bytes = 0）。 */
void agent_capture_note_enter(uint32_t point_index, const tc_point* point,
                             const uint64_t* param_block);

/* dispatch 在 handler 返回之后记一条：ret 按 point->sig->ret 的宽度取（TC_INT 取低 32 位，
 * TC_PTR 取 64 位，void 记 0 且 ret_width = 0）。 */
void agent_capture_note_exit(uint32_t point_index, const tc_point* point, uint64_t ret);

/* 读取一份快照；返回条数。不消费环。 */
size_t agent_capture_read(agent_capture_entry* out, size_t max_entries);

/* first/last/dropped 等；参数为空时该字段不动。truncated = 环载荷截断 + 参数前缀被 clamp。 */
void agent_capture_stats(uint64_t* first_seq, uint64_t* last_seq, uint64_t* dropped,
                         uint64_t* truncated);

/* 把当前 ring 快照写成 cfg 同目录的 capture.jsonl（截断重写）；只在 IPC 线程调用。 */
void agent_capture_flush(void);

#endif
