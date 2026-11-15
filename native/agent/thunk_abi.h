/* thunk 是生成出来的普通 C 函数（一个签名一个，per-point 内嵌 point_index）。与 tc_dispatch
 * 之间就三条硬要求：形参按 width 用窄类型、返回值按 ret_width 掩码、void 点回 0。
 * 前两条是「不这样会漏脏位」—— 形参用 int64_t 接 int 会把实参高 32 位的垃圾当值，
 * 返回值不掩码会漏 `(unsigned char)` 的清零（反汇编实测 gcc 会省掉）。
 * 生成的 thunk 必须留 noinline：内联后 point_index 与调用点混在一起，出问题对不上号。
 *
 * 不用汇编：MinGW 的 naked + 内联汇编在 -masm=intel 与默认 AT&T 之间不可共存，实测救不回来。
 */
#ifndef TC_THUNK_ABI_H
#define TC_THUNK_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint64_t tc_dispatch(unsigned point_index, const uint64_t* param_block);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* TC_THUNK_ABI_H */
