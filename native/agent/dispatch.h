/* 设施侧手写的一半：一个点的状态，和一次调用怎么从 thunk 走到 handler 再走回原函数。
 *
 * thunk 是生成物（thunks_gen.c，合同见 thunk_abi.h），它只做两件事：把实参搬进 param_block、
 * 把 tc_dispatch 的返回值放回返回寄存器。其余判断都在这里：按签名装 tc_call、调 handler、
 * 决定要不要执行原实现、把返回值交回去。所以加一个点不用改本文件。
 *
 * 这里不认识游戏，也不认识模块基址 —— 点表校验、detour 安装、IPC 都在别处。别名解析在这里
 * 有一份：call 能力要按别名造 tc_call（tc_call_new），而 dispatch 本来就读 k_points。
 * tc_dispatch_bind 是 tc_attach 的最小替身：只按 point_index 存 handler + 模式，返回值沿用
 * facility.h 里 tc_attach 的口径（3 = 已装，2 = 无 handler，1 = 点不存在，0 或负 = 参数错），
 * 好让真正的 tc_attach 之后能直接转调它。
 *
 * tc_call_next 走「调原函数入口」这条路，不是在 dispatch 里保存进 thunk 时的寄存器现场：
 * thunk_abi.h 合同 4 已经规定参数寄存器在被 tc_dispatch 用掉之前就搬进了 param_block ——
 * 到 dispatch 手里时 rcx/rdx/r8/r9 里早就不是原始值，想留现场只能改 thunk 生成物，而那份
 * 合同是冻结的。反过来「再调一次原函数」的调用环境是完备的：实参全在 param_block 里，
 * 按 Win64 重新装进 rcx/rdx/r8/r9、栈参数重新放到 [rsp+0x20+8*(i-4)]、shadow 由调用点分配，
 * 原函数看到的东西与它被游戏直接调时相同（callee-saved 不用碰：thunk 不碰它们，tc_dispatch
 * 与这段调用都守 ABI）。
 *
 * 「装寄存器」这一步不写内联汇编：本文件要同时经 CMake（默认 AT&T 语法）和判据命令
 * （-masm=intel）编译，而 .intel_syntax/.att_syntax 没法在两种模式下都正确复原汇编器状态
 * （实测 -masm=intel 下 `.att_syntax prefix` 之后编译器继续按 Intel 发指令，汇编器报
 * operand size mismatch）。改成按 argc 选调用点的函数指针类型，让编译器自己填寄存器和栈槽：
 * 机器码与手写还原逐条等价。代价是 17 个 case（TC_MAX_ARGS = 16），而且形参个数必须与真实
 * 签名相同 —— 随便换个函数指针类型去调，标准里就是 UB。
 *
 * 已知边界（都不在 facility.h 的 tc_kind 里，出不了这两条）：
 *   - 只有整数/指针参数：浮点走 xmm0-3，这里不还原。
 *   - 变参函数不在支持范围：AL 里的向量参数个数不还原。
 */
#ifndef AGENT_DISPATCH_H
#define AGENT_DISPATCH_H

#include <stdint.h>

#include "facility.h"
#include "points.h"    /* tc_sig：签名只有一种形状，别在这里复制一份 */
#include "thunk_abi.h" /* tc_dispatch 的声明 */

typedef struct {
    const tc_sig*  sig;   /* 来自点表：argc / ret / kind / width */
    void*          next;  /* 原函数入口；现实里是 forward_hook_install 返回的 trampoline，可为 NULL */
    tc_capability  cap;
    void (*handler)(tc_call*);
} tc_point_binding;

/* 登记一个点；返回值同 tc_attach（见上）。重复登记按最后一次生效，但**不碰启用位**：
 * 启用位归调用方管（见 tc_dispatch_set_enabled），重绑一次不该把停用的点悄悄打开。 */
int tc_dispatch_bind(unsigned point_index, const tc_point_binding* binding);

/* 运行期启用位，按 point_index（就是 tc_dispatch 的第一个参数）寻址，默认全开。
 * 停用 = tc_dispatch 不调 handler、直接执行原实现；入口字节不变，detour 照旧进 tc_dispatch。
 * 只对 observe/replace 有意义，call 点不认这一位（它本来就没有 detour）。
 * 返回 0 成功，1 = point_index 超出表长（没登记就设位也算成功：位不依赖绑定）。 */
int tc_dispatch_set_enabled(unsigned point_index, int enabled);

/* 这个点的 handler 真被执行过多少次（bypass 的、没绑 handler 的、从游戏侧进到 call 分支的
 * 都不算）。越界（>= TC_DISPATCH_MAX_POINTS）回 0。
 *
 * 设施状态表靠它吐 hits，所以它是读接口：计数只在 tc_dispatch 里加。 */
uint64_t tc_dispatch_hits(unsigned point_index);

/* call 能力（tc_call_new / tc_call_invoke / tc_call_free，声明在 facility.h）在这里实现。
 *
 * **tc_call_invoke 只能在游戏主线程调。** 它直接进原函数，而原函数是游戏代码：碰的是
 * 关卡/仿真状态，那些状态只在主线程被读改写（坑表里「触发链只能在主线程执行」同一条）。
 * 本文件不做线程校验也不做转发——post 是调用方的事：IPC 在线程里跑（ipc.c），它要发起
 * 游戏调用就得先 agent_pump_post 到 pump（主线程）再执行，现成的样板是 call.c 的
 * agent_call_submit。 */

#endif /* AGENT_DISPATCH_H */
