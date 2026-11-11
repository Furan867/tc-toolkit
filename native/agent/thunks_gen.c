/* 生成物：不要手改。改 tools/signatures.py 后重跑 tools/gen_points.py。
 *
 * tools/gen_points.py v1 | 2026-11-11T10:41:46Z | exe pe=0x62b1000/0x6aa7a6cd/0x955c2d | game_build_id=25294874
 *
 * 合同：native/agent/thunk_abi.h。一个点一个普通 C 函数，零汇编：hook 的 jmp 进入
 * thunk 时栈上就是「被 call」的布局（[rsp] 返回地址、调用者的 32 字节 shadow、
 * 第 5 参起在 [rsp+0x28]），编译器为普通函数生成的序言正好对得上。
 *
 * 形参类型按宽窄选：用 int64_t 接 int 会把实参高 32 位的垃圾当成值。
 * 返回值一律 uint64_t 并按 ret_width 掩码 ——「窄返回写窄类型」是错的，C 只保证
 * 低 N 位有效，gcc 会省掉清零（反汇编实测无 movzbl），脏高位会让游戏把 false 读成
 * true。blk 里的窄整型要显式符号扩展。
 *
 * `noinline`：内联后 point_index 常量与调用点混在一起、尾调用还会把栈帧抹掉，
 * 出问题时对不上号。`used`：本文件里没取它的地址（地址在 points_gen.c 的点表），
 * 不留这个属性会被当死代码删掉。不带 static —— 点表在另一个编译单元里取它。
 */
#include <stdint.h>

#include "thunk_abi.h"

/* frame.tick（签名 2p_1i4_i1），point_index = 0 */
__attribute__((noinline, used))
uint64_t tc_pt_frame_tick(void* a0, void* a1, int a2)
{
    const uint64_t blk[3] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)(int64_t)a2 };
    return tc_dispatch(0u, blk) & 0xFFull;
}

/* sim.do（签名 1p_1i1_1i8_void），point_index = 1 */
__attribute__((noinline, used))
void tc_pt_sim_do(void* a0, unsigned char a1, int64_t a2)
{
    const uint64_t blk[3] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)a2 };
    (void)tc_dispatch(1u, blk);
}

/* sim.gen_source（签名 10p_void），point_index = 2 */
__attribute__((noinline, used))
void tc_pt_sim_gen_source(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7, void* a8, void* a9)
{
    const uint64_t blk[10] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4, (uint64_t)a5, (uint64_t)a6, (uint64_t)a7, (uint64_t)a8, (uint64_t)a9 };
    (void)tc_dispatch(2u, blk);
}

/* sim.jit（签名 1p_1i4_void），point_index = 3 */
__attribute__((noinline, used))
void tc_pt_sim_jit(void* a0, int a1)
{
    const uint64_t blk[2] = { (uint64_t)a0, (uint64_t)(int64_t)a1 };
    (void)tc_dispatch(3u, blk);
}

/* sim.parse_state（签名 1p_2i4_1p_void），point_index = 4 */
__attribute__((noinline, used))
void tc_pt_sim_parse_state(void* a0, int a1, int a2, void* a3)
{
    const uint64_t blk[4] = { (uint64_t)a0, (uint64_t)(int64_t)a1, (uint64_t)(int64_t)a2, (uint64_t)a3 };
    (void)tc_dispatch(4u, blk);
}

/* sim.preorder（签名 8p_void），point_index = 5 */
__attribute__((noinline, used))
void tc_pt_sim_preorder(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6, void* a7)
{
    const uint64_t blk[8] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (uint64_t)a3, (uint64_t)a4, (uint64_t)a5, (uint64_t)a6, (uint64_t)a7 };
    (void)tc_dispatch(5u, blk);
}
