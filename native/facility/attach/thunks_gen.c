/* 生成物：不要手改。改 tools/signatures.py 后重跑 tools/gen_points.py。
 *
 * tools/gen_points.py v1 | 2026-11-15T12:22:25Z | exe pe=0x62b1000/0x6aa7a6cd/0x955c2d | game_build_id=25294874
 *
 * 返回值按 ret_width 掩码，不能改成写窄返回类型：C 不保证高位清零（反汇编实测
 * 无 movzbl），脏高位会让游戏把 false 读成 true。
 */
#include <stdint.h>

#include "attach/thunk_abi.h"

/* frame.pump（签名 0args_void），point_index = 0 */
__attribute__((noinline, used))
void tc_pt_frame_pump(void)
{
    (void)tc_dispatch(0u, NULL);
}

/* frame.tick（签名 2p_1i4_i1），point_index = 1 */
__attribute__((noinline, used))
uint64_t tc_pt_frame_tick(void* a0, void* a1, int a2)
{
    const uint64_t blk[3] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)(int64_t)a2 };
    return tc_dispatch(1u, blk) & 0xFFull;
}

/* sim.do（签名 1p_1i1_1i8_void），point_index = 2 */
__attribute__((noinline, used))
void tc_pt_sim_do(void* a0, unsigned char a1, int64_t a2)
{
    const uint64_t blk[3] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)a2 };
    (void)tc_dispatch(2u, blk);
}

/* sim.gen_source（签名 10p_void），point_index = 3 */
__attribute__((noinline, used))
void tc_pt_sim_gen_source(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7, void* a8, void* a9)
{
    const uint64_t blk[10] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4, (uint64_t)a5, (uint64_t)a6, (uint64_t)a7, (uint64_t)a8, (uint64_t)a9 };
    (void)tc_dispatch(3u, blk);
}

/* sim.jit（签名 1p_1i4_void），point_index = 4 */
__attribute__((noinline, used))
void tc_pt_sim_jit(void* a0, int a1)
{
    const uint64_t blk[2] = { (uint64_t)a0, (uint64_t)(int64_t)a1 };
    (void)tc_dispatch(4u, blk);
}

/* sim.max（签名 2i8_i8），point_index = 5 */
__attribute__((noinline, used))
uint64_t tc_pt_sim_max(int64_t a0, int64_t a1)
{
    const uint64_t blk[2] = { (uint64_t)a0, (uint64_t)a1 };
    return tc_dispatch(5u, blk) & ~0ull;
}

/* sim.parse_state（签名 1p_2i4_1p_void），point_index = 6 */
__attribute__((noinline, used))
void tc_pt_sim_parse_state(void* a0, int a1, int a2, void* a3)
{
    const uint64_t blk[4] = { (uint64_t)a0, (uint64_t)(int64_t)a1, (uint64_t)(int64_t)a2, (uint64_t)a3 };
    (void)tc_dispatch(6u, blk);
}

/* sim.preorder（签名 8p_void），point_index = 7 */
__attribute__((noinline, used))
void tc_pt_sim_preorder(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    const uint64_t blk[8] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4, (uint64_t)a5, (uint64_t)a6, (uint64_t)a7 };
    (void)tc_dispatch(7u, blk);
}

/* sim.rotl（签名 1i8_1i4_i8），point_index = 8 */
__attribute__((noinline, used))
uint64_t tc_pt_sim_rotl(int64_t a0, int a1)
{
    const uint64_t blk[2] = { (uint64_t)a0, (uint64_t)(int64_t)a1 };
    return tc_dispatch(8u, blk) & ~0ull;
}
