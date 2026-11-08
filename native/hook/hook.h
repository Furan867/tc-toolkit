/* 通用 inline hook 机制：只认「目标地址 + 已核实的 prologue 字节 + detour」。
 *
 * 这里**不做反汇编/重定位**：prologue 的长度和字节必须由画像/目标表提前核实，
 * 且这段 prologue 不能含 RIP 相对寻址或相对分支。运行时只做：
 *   - 校验 prologue 字节；
 *   - 分配可执行 trampoline；
 *   - 把 prologue 原样拷进去，再接一条绝对跳回目标+PrologueLen；
 *   - 把目标入口改成 jmp detour；停用时恢复原字节。
 *
 * 这样版本/签名风险在画像侧暴露，机制层不会临场猜指令边界。安装/停用要求调用方
 * 已暂停目标线程（agent 负责）；本层不加锁、不等待在途调用。
 */
#ifndef FORWARD_HOOK_H
#define FORWARD_HOOK_H

#include <stddef.h>

typedef struct forward_hook forward_hook;

/* 成功返回 0；失败返回非 0。
   `expected`/`expected_len` 是目标入口的原始字节；`prologue_len` 必须 >= 5 且 <=
   expected_len。`original` 返回可调用原函数的指针；`*hook_out` 供 disable。
   目标入口必须是可写可执行页（本函数会临时 VirtualProtect）。 */
int forward_hook_install(void* target, void* detour, const unsigned char* expected,
                         size_t expected_len, size_t prologue_len,
                         forward_hook** hook_out, void** original);

/* 恢复目标入口字节；trampoline 释放。调用方必须保证没有线程在 target/trampoline 内。 */
void forward_hook_disable(forward_hook* hook);

#endif
