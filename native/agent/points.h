/* 点表的 C 形状 + 生成物契约。
 *
 * points_gen.c 与 thunks_gen.c 由 tools/gen_points.py 生成，不要手改。
 * 两个生成物必须同一次生成：thunk 用 point_index 索引 k_points。
 */
#ifndef TC_POINTS_H
#define TC_POINTS_H

#include <stdint.h>

#include "facility.h" /* TC_MAX_ARGS */

typedef enum {
    TC_MOD_EXE         = 1,
    TC_MOD_GAME_ENGINE = 2,
    TC_MOD_COMPILE     = 3,
} tc_module;

/* 谁接这个点。USER = 产品在注册期用 tc_attach 登记 handler；FRAME = 设施自己接管
 * （主线程 pump 的帧来源），装 detour 前不等产品注册 —— 泵是设施内部的机制，不是产品能力。 */
typedef enum {
    TC_POINT_USER  = 0,
    TC_POINT_FRAME = 1,
} tc_point_kind;

/* 宽度是参数的字节数（指针恒 8）。它不决定寄存器分配——x64 每个槽都是 8 字节——
 * 只用于返回值取 32/64 位和 capture 拷贝多少。 */
typedef struct {
    uint8_t argc;
    uint8_t ret; /* 0 = void，否则 tc_kind */
    uint8_t kind[TC_MAX_ARGS];
    uint8_t width[TC_MAX_ARGS];
} tc_sig;

typedef struct {
    const char*    alias;
    uint8_t        module;
    uint8_t        kind; /* tc_point_kind */
    uint32_t       rva;
    const uint8_t* prologue;
    uint16_t       prologue_len;
    const tc_sig*  sig;
    /* capture 从 param_block 拷多少字节。**必须 <= 8*argc**，超了会读越 param_block
     * 末尾。这里存的是手写值，capture 侧按 min(copy_bytes, 8*argc) 取用——
     * 不在生成器里 clamp，因为生成器不该知道 capture 的缓冲怎么排。
     * 它不描述参数指向的内存——跟随指针拷贝不在第一版范围内（会读到调用方的
     * 临时缓冲，崩在谁身上说不清）。 */
    uint16_t       copy_bytes;
    /* thunk 入口地址。同一个签名的多个点指向同一个 thunk，
     * 由 thunk 自己从 k_points 取回 point_index。 */
    void*          thunk;
} tc_point;

extern const tc_point  k_points[];
extern const unsigned  k_points_count;
extern const uint32_t  k_points_build_id; /* 生成时的 game_build_id */
extern const char      k_points_stamp[];  /* 生成时间与工具版本，排查用 */

#endif /* TC_POINTS_H */
