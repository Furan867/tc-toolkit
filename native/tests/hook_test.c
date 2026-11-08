/* forward_hook 的离线判据：在自建可执行页上装 hook，不碰游戏/用户进程。 */
#include "hook.h"

#include <windows.h>

#include <stdio.h>
#include <string.h>

typedef int (*fn)(void);

static int detour(void) { return 42; }

int main(void) {
    /* mov eax, 7; ret */
    static const unsigned char code[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    unsigned char* target = (unsigned char*)VirtualAlloc(NULL, 64,
                                                         MEM_COMMIT | MEM_RESERVE,
                                                         PAGE_EXECUTE_READWRITE);
    if (target == NULL) { fprintf(stderr, "VirtualAlloc failed\n"); return 1; }
    memcpy(target, code, sizeof code);

    forward_hook* hook = NULL;
    void* original = NULL;
    int rc = forward_hook_install(target, (void*)detour, code, sizeof code, 5, &hook, &original);
    if (rc != 0) { fprintf(stderr, "install rc=%d\n", rc); return 2; }
    if (((fn)target)() != 42) { fprintf(stderr, "detour not hit\n"); return 3; }
    int ov = ((fn)original)();
    if (ov != 7) { fprintf(stderr, "original not callable\n"); return 4; }

    forward_hook_disable(hook);
    if (((fn)target)() != 7) { fprintf(stderr, "restore failed\n"); return 5; }
    VirtualFree(target, 0, MEM_RELEASE);
    puts("hook_test OK");
    return 0;
}
