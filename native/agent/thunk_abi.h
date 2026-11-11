/* thunk 与 dispatch 之间的唯一合同。
 *
 * thunk 是**生成出来的普通 C 函数**，一个签名一个，per-point 内嵌 point_index。
 * 不用汇编，原因是实测：MinGW 的 naked + 内联汇编在 -masm=intel 与默认 AT&T
 * 之间没法共存（写 .intel_syntax/.att_syntax 都救不回来）。而 hook 的 jmp 进入
 * thunk 时，栈上就是"被 call"的布局（[rsp] 返回地址、调用者的 32 字节 shadow、
 * 第 5 参起在 [rsp+0x28]），正是编译器为普通 C 函数生成的序言所期待的。
 *
 * 生成物形如：
 *
 *   __attribute__((noinline, used))
 *   static void thunk_gen_3(void* a0, void* a1, int a2)
 *   {
 *       const uint64_t blk[3] = { (uint64_t)a0, (uint64_t)a1, (uint64_t)(int64_t)a2 };
 *       (void)tc_dispatch(7, blk);          // 7 = 本点在 k_points 里的下标
 *   }
 *
 * 合同（生成器与 dispatch 都必须遵守）：
 *
 * 1. 形参类型按签名的 kind/width 选：PTR→void*，INT/4→int，INT/8→int64_t，
 *    INT/1→unsigned char。**窄类型必须用窄形参**：用 int64_t 接一个 int 会把
 *    高 32 位的垃圾当成值（MSVC 不保证窄整型实参的高位）。
 * 2. 返回类型一律 `uint64_t`，由 thunk 按 `ret_width` 掩码（1→`0xFF`、4→`0xFFFFFFFF`、8→不掩）。
 *    理由：C 只保证「返回窄类型时低 N 位有效」，gcc 对 `return (unsigned char)x` 会省掉清零
 *    （反汇编实测：`call tc_dispatch` 后直接 ret，没有 movzbl）。掩码让「整 64 位干净」变成
 *    语言保证，不依赖调用方只读 al。
 *    **未验证**：曾有假设认为脏高位会让游戏把 false 读成 true、导致菜单点不动；但游戏调
 *    用点读 al 还是 eax 没有反汇编证据，而 Nim bool + gcc 惯例倾向读 al。别把它当结论用。
 * 3. blk 是 argc 个 8 字节槽，按签名顺序；窄类型在这里显式符号/零扩展到 64 位。
 * 4. tc_dispatch 的第一个参数是**本点的 k_points 下标常量**，per-point 不同。
 *    void 点忽略返回值；非 void 点 `return tc_dispatch(...) & mask`，脏高位由掩码清掉。
 * 5. noinline 必须保留：内联后 point_index 常量会与调用点混在一起，尾调用又会让
 *    栈帧消失，出问题时对不上号。used 保证它不被当死代码删掉（点表里取它的地址）。
 *
 * 代价（明确接受）：每个点一份机器码，几十字节；窄整型与指针以外的东西
 * （浮点、按值结构体、变参的 AL）都不支持——签名表里出现就直接报错。
 */
#ifndef TC_THUNK_ABI_H
#define TC_THUNK_ABI_H

#include <stdint.h>

/* thunk 的公共入口。实现在 dispatch.c，生成物只调它。 */
uint64_t tc_dispatch(unsigned point_index, const uint64_t* param_block);

#endif /* TC_THUNK_ABI_H */
