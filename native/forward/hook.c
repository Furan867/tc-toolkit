/* 通用 inline hook 机制（x64，5 字节 rel32）。不负责线程暂停；调用方必须保证
 * 目标入口不在任何线程的 RIP 里。 */
#include "hook.h"

#include <windows.h>
#include <stdio.h>

#include <stdint.h>
#include <string.h>

struct forward_hook {
    void* target;
    void* trampoline;
    void* stub;
    unsigned char original[16];
    size_t patch_len;
};

/* x64: jmp qword ptr [rip+0] + 8 字节绝对地址。不能改成 mov rax,imm; jmp rax：
   那会把原函数的 EAX 返回值改掉（trampoline 回到原函数尾部时会拿 RAX 当返回值）。 */
static const unsigned char kJmpIndirect[] = {0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

/* 分配一块离 target 不超过 ±2GB 的可执行内存：rel32 只覆盖这个范围。
   先试 target 两侧，再退回普通 VirtualAlloc（普通分配若恰好落在范围内也可用）。 */
static unsigned char* alloc_near(void* target, size_t size) {
    const uintptr_t base = (uintptr_t)target;
    const uintptr_t step = 0x10000;  /* 64 KiB：VirtualAlloc 的分配粒度 */
    for (uintptr_t distance = step; distance < 0x70000000ULL; distance += step) {
        uintptr_t candidates[2];
        candidates[0] = base + distance;
        candidates[1] = base - distance;
        for (int i = 0; i < 2; ++i) {
            uintptr_t address = candidates[i];
            if (address < step || address > UINTPTR_MAX - size) continue;
            void* block = VirtualAlloc((void*)address, size, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_EXECUTE_READWRITE);
            if (block != NULL) return (unsigned char*)block;
        }
    }
    return (unsigned char*)VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE,
                                        PAGE_EXECUTE_READWRITE);
}

static int make_writable(void* address, size_t size, DWORD* old_protect) {
    return VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, old_protect) != 0;
}

int forward_hook_install(void* target, void* detour, const unsigned char* expected,
                         size_t expected_len, size_t prologue_len,
                         forward_hook** hook_out, void** original) {
    if (target == NULL || detour == NULL || expected == NULL || hook_out == NULL ||
        original == NULL || prologue_len < 5 || prologue_len > expected_len ||
        prologue_len > sizeof(((forward_hook*)0)->original)) {
        return 1;
    }
    if (memcmp(target, expected, expected_len) != 0) return 2;

    /* target 到 detour 未必在 ±2GB；先在两公里内放一条绝对跳 stub，target 只跳到 stub。
       trampoline 负责原函数，位置不受 rel32 限制。 */
    unsigned char* stub = alloc_near(target, sizeof kJmpIndirect);
    if (stub == NULL) return 3;
    memcpy(stub, kJmpIndirect, sizeof kJmpIndirect);
    uintptr_t detour_address = (uintptr_t)detour;
    memcpy(stub + 6, &detour_address, sizeof detour_address);
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof kJmpIndirect);

    /* 跳回 target+prologue_len 需要一条绝对跳；trampoline 先拷 prologue，再放这条跳。 */
    const size_t tramp_size = prologue_len + sizeof kJmpIndirect;
    unsigned char* tramp = (unsigned char*)VirtualAlloc(NULL, tramp_size,
                                                        MEM_COMMIT | MEM_RESERVE,
                                                        PAGE_EXECUTE_READWRITE);
    if (tramp == NULL) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return 3;
    }
    memcpy(tramp, expected, prologue_len);
    memcpy(tramp + prologue_len, kJmpIndirect, sizeof kJmpIndirect);
    uintptr_t back = (uintptr_t)target + prologue_len;
    memcpy(tramp + prologue_len + 6, &back, sizeof back);

    /* rel32 只能覆盖 ±2GB；trampoline 不在范围内就拒绝，不做绝对入口跳（会占 14 字节
       且要改写更多 prologue，留给画像/后续版本）。 */
    intptr_t delta = (intptr_t)((unsigned char*)stub - (unsigned char*)target - 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        VirtualFree(stub, 0, MEM_RELEASE);
        return 4;
    }

    forward_hook* hook = (forward_hook*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                  sizeof *hook);
    if (hook == NULL) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return 5;
    }
    hook->target = target;
    hook->trampoline = tramp;
    hook->stub = stub;
    hook->patch_len = 5;
    memcpy(hook->original, target, 5);

    DWORD old_protect = 0;
    if (!make_writable(target, 5, &old_protect)) {
        HeapFree(GetProcessHeap(), 0, hook);
        VirtualFree(tramp, 0, MEM_RELEASE);
        VirtualFree(stub, 0, MEM_RELEASE);
        return 6;
    }
    unsigned char patch[5] = {0xE9, 0, 0, 0, 0};
    int32_t rel = (int32_t)delta;
    memcpy(patch + 1, &rel, sizeof rel);
    memcpy(target, patch, sizeof patch);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof patch);
    DWORD ignored = 0;
    VirtualProtect(target, 5, old_protect, &ignored);

    *hook_out = hook;
    *original = tramp;
    return 0;
}

void forward_hook_disable(forward_hook* hook) {
    if (hook == NULL) return;
    DWORD old_protect = 0;
    if (make_writable(hook->target, hook->patch_len, &old_protect)) {
        memcpy(hook->target, hook->original, hook->patch_len);
        FlushInstructionCache(GetCurrentProcess(), hook->target, hook->patch_len);
        DWORD ignored = 0;
        VirtualProtect(hook->target, hook->patch_len, old_protect, &ignored);
    }
    VirtualFree(hook->trampoline, 0, MEM_RELEASE);
    VirtualFree(hook->stub, 0, MEM_RELEASE);
    HeapFree(GetProcessHeap(), 0, hook);
}
