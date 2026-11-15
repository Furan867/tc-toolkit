/* 生成物：不要手改。改 tools/signatures.py 后重跑 tools/gen_points.py。
 *
 * tools/gen_points.py v1 | 2026-11-15T12:22:25Z | exe pe=0x62b1000/0x6aa7a6cd/0x955c2d | game_build_id=25294874
 * 点 9 个，唯一签名 9 个
 *
 * k_points.thunk 是函数指针转成 void*（attach/points.h 里那个字段本来就是 void*）——
 * ISO C 不认这条转换，只有 -Wpedantic 会报；不是类型写错，别改。
 */
#include <stdint.h>

#include "attach/points.h"

/* 序言字节。长度见 k_points 的 prologue_len。 */
static const uint8_t k_prologue_frame_pump[] = { 0x41, 0x55, 0x41, 0x54, 0x57 };
static const uint8_t k_prologue_frame_tick[] = { 0x48, 0x83, 0xec, 0x38, 0x48, 0x89, 0x54, 0x24, 0x20 };
static const uint8_t k_prologue_sim_do[] = { 0x41, 0x54, 0x55, 0x57, 0x56 };
static const uint8_t k_prologue_sim_gen_source[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55 };
static const uint8_t k_prologue_sim_jit[] = { 0x57, 0x56, 0x53, 0x48, 0x83, 0xec, 0x30 };
static const uint8_t k_prologue_sim_max[] = { 0x48, 0x39, 0xd1, 0x48, 0x89, 0xd0 };
static const uint8_t k_prologue_sim_parse_state[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55 };
static const uint8_t k_prologue_sim_preorder[] = { 0x41, 0x57, 0xb8, 0x78, 0x15, 0x00, 0x00 };
static const uint8_t k_prologue_sim_rotl[] = { 0x48, 0x89, 0xc8, 0x89, 0xd1 };

/* 签名。kind/width 按 TC_MAX_ARGS 写满，没用到的槽是 0。 */
static const tc_sig k_sig_0args_void = {
    .argc = 0,
    .ret = 0,
    .ret_width = 0,
    .kind = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_2p_1i4_i1 = {
    .argc = 3,
    .ret = 1,
    .ret_width = 1,
    .kind = { 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 8, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_1p_1i1_1i8_void = {
    .argc = 3,
    .ret = 0,
    .ret_width = 0,
    .kind = { 2, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 1, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_10p_void = {
    .argc = 10,
    .ret = 0,
    .ret_width = 0,
    .kind = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_1p_1i4_void = {
    .argc = 2,
    .ret = 0,
    .ret_width = 0,
    .kind = { 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_2i8_i8 = {
    .argc = 2,
    .ret = 1,
    .ret_width = 8,
    .kind = { 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_1p_2i4_1p_void = {
    .argc = 4,
    .ret = 0,
    .ret_width = 0,
    .kind = { 2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 4, 4, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_8p_void = {
    .argc = 8,
    .ret = 0,
    .ret_width = 0,
    .kind = { 2, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 8, 8, 8, 8, 8, 8, 8, 0, 0, 0, 0, 0, 0, 0, 0 },
};
static const tc_sig k_sig_1i8_1i4_i8 = {
    .argc = 2,
    .ret = 1,
    .ret_width = 8,
    .kind = { 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    .width = { 8, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
};

/* thunk 入口：定义在 thunks_gen.c（C 生成物），这里只声明。 */
void tc_pt_frame_pump(void);
uint64_t tc_pt_frame_tick(void* a0, void* a1, int a2);
void tc_pt_sim_do(void* a0, unsigned char a1, int64_t a2);
void tc_pt_sim_gen_source(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7, void* a8, void* a9);
void tc_pt_sim_jit(void* a0, int a1);
uint64_t tc_pt_sim_max(int64_t a0, int64_t a1);
void tc_pt_sim_parse_state(void* a0, int a1, int a2, void* a3);
void tc_pt_sim_preorder(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7);
uint64_t tc_pt_sim_rotl(int64_t a0, int a1);

const tc_point k_points[] = {
    {
        .alias = "frame.pump",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_FRAME,
        .rva = 0x27bf70u,
        .prologue = k_prologue_frame_pump,
        .prologue_len = 5,
        .sig = &k_sig_0args_void,
        .copy_bytes = 0,
        .thunk = (void*)tc_pt_frame_pump,
    },
    {
        .alias = "frame.tick",
        .module = TC_MOD_GAME_ENGINE,
        .kind = TC_POINT_FRAME,
        .rva = 0x21800u,
        .prologue = k_prologue_frame_tick,
        .prologue_len = 9,
        .sig = &k_sig_2p_1i4_i1,
        .copy_bytes = 24,
        .thunk = (void*)tc_pt_frame_tick,
    },
    {
        .alias = "sim.do",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0x261850u,
        .prologue = k_prologue_sim_do,
        .prologue_len = 5,
        .sig = &k_sig_1p_1i1_1i8_void,
        .copy_bytes = 24,
        .thunk = (void*)tc_pt_sim_do,
    },
    {
        .alias = "sim.gen_source",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0x251e10u,
        .prologue = k_prologue_sim_gen_source,
        .prologue_len = 6,
        .sig = &k_sig_10p_void,
        .copy_bytes = 16,
        .thunk = (void*)tc_pt_sim_gen_source,
    },
    {
        .alias = "sim.jit",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0x21cc60u,
        .prologue = k_prologue_sim_jit,
        .prologue_len = 7,
        .sig = &k_sig_1p_1i4_void,
        .copy_bytes = 16,
        .thunk = (void*)tc_pt_sim_jit,
    },
    {
        .alias = "sim.max",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0xc7ee0u,
        .prologue = k_prologue_sim_max,
        .prologue_len = 6,
        .sig = &k_sig_2i8_i8,
        .copy_bytes = 16,
        .thunk = (void*)tc_pt_sim_max,
    },
    {
        .alias = "sim.parse_state",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0xe26c0u,
        .prologue = k_prologue_sim_parse_state,
        .prologue_len = 6,
        .sig = &k_sig_1p_2i4_1p_void,
        .copy_bytes = 32,
        .thunk = (void*)tc_pt_sim_parse_state,
    },
    {
        .alias = "sim.preorder",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0x180d00u,
        .prologue = k_prologue_sim_preorder,
        .prologue_len = 7,
        .sig = &k_sig_8p_void,
        .copy_bytes = 64,
        .thunk = (void*)tc_pt_sim_preorder,
    },
    {
        .alias = "sim.rotl",
        .module = TC_MOD_EXE,
        .kind = TC_POINT_USER,
        .rva = 0xc3290u,
        .prologue = k_prologue_sim_rotl,
        .prologue_len = 5,
        .sig = &k_sig_1i8_1i4_i8,
        .copy_bytes = 16,
        .thunk = (void*)tc_pt_sim_rotl,
    },
};
const unsigned k_points_count = sizeof k_points / sizeof k_points[0];

const uint32_t k_points_build_id = 25294874u; /* game_build_id=25294874，仅信息展示 */
/* 构建身份：三个字段与进程内读同一张 PE 头得到的一致才算同一份构建。 */
const tc_pe_id k_points_pe_id = {
    .image_size = 0x62b1000u,
    .timestamp = 0x6aa7a6cdu,
    .checksum = 0x955c2du,
};
const char k_points_stamp[] = "tools/gen_points.py v1 | 2026-11-15T12:22:25Z | exe pe=0x62b1000/0x6aa7a6cd/0x955c2d | game_build_id=25294874";
