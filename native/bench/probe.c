#include <windows.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#include "facility_host.h"
#include "hook.h"
#include "payload.h"

typedef struct {
    int64_t len;
    const unsigned char* ptr;
} nim_string;

typedef struct {
    nim_string code;
    int64_t entry;
    nim_string error;
} compile_result;

_Static_assert(sizeof(nim_string) == 16, "Win64 Nim string ABI");
_Static_assert(sizeof(compile_result) == 40, "Win64 compiler result ABI");

typedef struct { float x, y; } vec2;
typedef bool (*button_fn)(const char*, vec2, int);
typedef void (*jit_fn)(const nim_string*, int);
typedef compile_result* (*compile_fn)(compile_result*, const nim_string*, int);

static const unsigned char button_prologue[] = {
    0x48, 0x83, 0xec, 0x38, 0x48, 0x89, 0x54, 0x24, 0x20,
};
static const unsigned char jit_prologue[] = {0x57, 0x56, 0x53, 0x48, 0x83, 0xec, 0x30};

/* These two identities distinguish Sandbox from other uses of the same UI label.
   The launcher pins the complete build before accepting either RVA. */
static const uintptr_t sandbox_caller_rva = 0x44a308;
static const uintptr_t sandbox_label_rva = 0x6a6401;
static const uintptr_t jit_rva = 0x21cc60;
static wchar_t evidence_dir[MAX_PATH];
static button_fn original_button;
static jit_fn original_jit;
static compile_fn original_compile;
static INIT_ONCE reference_once = INIT_ONCE_STATIC_INIT;
static bool ensure_reference(void);
static uintptr_t image_base;
static volatile LONG64 first_menu_ms;
static volatile LONG64 sandbox_last_ms;
/* 毫秒启动钟必须 64 位：接近 24.8 天时截断成 LONG 会变负，收据被下游判无效。 */
static volatile LONG64 attempted_ms;
static volatile LONG entered;
static volatile LONG sandbox_calls;
static volatile LONG compile_seq;
static volatile LONG jit_seq;
static volatile LONG button_calls;
static volatile LONG64 last_stage_ms;
static volatile LONG enter_failures;

/* 60 s 里「hook 从未跑到」「跑到但菜单没出现」「菜单出现了但没进板」在 evidence 里全长得一样，
   只能退化成一句「还没有进入 Sandbox」。stage.json 把这三段拆开。
   入板后停写：采样窗口内不该有本进程发出的一次文件 I/O。 */
#define STAGE_PUBLISH_INTERVAL_MS 1000

static bool publish(const wchar_t* name, const void* data, DWORD size) {
    /* 临时名带线程号：stage 会从按钮线程和编译线程并发刷新，共用一份 .tmp 会让两边同时写同一文件。
       REPLACE_EXISTING 是必须的 —— 同名终态要能刷新（stage.json 每秒一次，receipt 一次一条）。 */
    wchar_t path[MAX_PATH], part[MAX_PATH];
    if (swprintf(path, MAX_PATH, L"%ls\\%ls", evidence_dir, name) < 0 ||
        swprintf(part, MAX_PATH, L"%ls.%lu.tmp", path, (unsigned long)GetCurrentThreadId()) < 0)
        return false;
    const HANDLE file = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD count = 0;
    const bool written = WriteFile(file, data, size, &count, NULL) && count == size;
    const bool closed = CloseHandle(file) != 0;
    if (!written || !closed) {
        (void)DeleteFileW(part);
        return false;
    }
    if (MoveFileExW(part, path, MOVEFILE_WRITE_THROUGH | MOVEFILE_REPLACE_EXISTING) != 0)
        return true;
    (void)DeleteFileW(part);
    return false;
}

static void fail(const char* message, DWORD size) {
    (void)publish(L"failed.txt", message, size);
}

static void publish_stage(void) {
    char json[320];
    const int len = snprintf(
        json, sizeof json,
        "{\"pid\":%lu,\"button_calls\":%ld,\"sandbox_calls\":%ld,"
        "\"first_menu_ms\":%lld,\"sandbox_last_ms\":%lld,\"attempted_ms\":%lld,"
        "\"enter_failures\":%ld,\"entered\":%ld,\"compile_seq\":%ld,\"jit_seq\":%ld}\n",
        (unsigned long)GetCurrentProcessId(), (long)button_calls, (long)sandbox_calls,
        (long long)first_menu_ms, (long long)sandbox_last_ms, (long long)attempted_ms,
        (long)enter_failures, (long)entered, (long)compile_seq, (long)jit_seq);
    if (len > 0 && (size_t)len < sizeof json) (void)publish(L"stage.json", json, (DWORD)len);
}

/* 与编译线程并发，靠间隔与 publish 的原子替换保证读者永远不会看到半份 JSON。 */
static void stage_tick(void) {
    if (InterlockedCompareExchange(&entered, 0, 0) != 0) return;
    const LONG64 now = (LONG64)GetTickCount64();
    if (now - last_stage_ms < STAGE_PUBLISH_INTERVAL_MS) return;
    last_stage_ms = now;
    publish_stage();
}

static bool evidence(const wchar_t* kind, unsigned seq, int64_t entry, bench_bytes code,
                     const nim_string* source) {
    wchar_t name[48];
    if (seq > 64) return false;
    if (source != NULL) {
        if (source->ptr == NULL || source->len <= 0 || source->len > 8 * 1024 * 1024 ||
            swprintf(name, 48, L"%ls-%06u.si", kind, seq) < 0 ||
            !publish(name, source->ptr + 8, (DWORD)source->len)) return false;
    }
    if (swprintf(name, 48, L"%ls-%06u.bin", kind, seq) < 0 ||
        !publish(name, code.data, (DWORD)code.size)) return false;
    char json[128];
    const int len = snprintf(json, sizeof json, "{\"pid\":%lu,\"seq\":%u,\"entry\":%lld}\n",
                             (unsigned long)GetCurrentProcessId(), seq, (long long)entry);
    return len > 0 && (size_t)len < sizeof json &&
           swprintf(name, 48, L"%ls-%06u.json", kind, seq) >= 0 &&
           publish(name, json, (DWORD)len);
}

/* 先记录正在执行的一次，再判断延迟：两者都必须在同一毫秒值上，所以只取一次 now。
   全程 64 位（含 Interlocked 变体）：截成 LONG 在开机 24.8 天后变负、在 4.29e9 ms 时回绕。 */
static bool on_button(const char* label, vec2 size, int flags) {
    const uintptr_t caller = (uintptr_t)__builtin_return_address(0);
    const bool clicked = original_button(label, size, flags);
    InterlockedIncrement(&button_calls);
    if (caller != image_base + sandbox_caller_rva ||
        (uintptr_t)label != image_base + sandbox_label_rva) {
        stage_tick();
        return clicked;
    }
    const LONG64 now = (LONG64)GetTickCount64();
    InterlockedIncrement(&sandbox_calls);
    InterlockedExchange64(&sandbox_last_ms, now);
    const LONG64 first = InterlockedCompareExchange64(&first_menu_ms, now, 0);
    if (!bench_menu_delay_elapsed(first, now)) {
        publish_stage();
        return clicked;
    }
    if (InterlockedCompareExchange64(&attempted_ms, now, 0) != 0) {
        publish_stage();
        return clicked;
    }
    if (!publish(L"entered.txt", "sandbox\n", 8)) {
        InterlockedIncrement(&enter_failures);
        publish_stage();
        return clicked;
    }
    /* 置位于 stage_tick 停写之后：stage.json 的最后一份要能读出 entered=1，否则失败档会把
       「已入板」读成「还在菜单」。 */
    InterlockedExchange(&entered, 1);
    publish_stage();
    return true;
}

static void on_jit(const nim_string* blob, int entry) {
    if (InterlockedCompareExchange(&entered, 0, 0) != 0) {
        bench_bytes bytes;
        const unsigned seq = (unsigned)InterlockedIncrement(&jit_seq);
        if (blob == NULL || !bench_payload(blob->ptr, blob->len, entry, &bytes) ||
            !evidence(L"jit", seq, entry, bytes, NULL)) fail("jit receipt failed\n", 19);
        publish_stage();
    }
    original_jit(blob, entry);
}

__declspec(dllexport) compile_result* compile(compile_result* result, const nim_string* source,
                                             int flags) {
    if (!ensure_reference()) abort();
    compile_result* actual = original_compile(result, source, flags);
    if (InterlockedCompareExchange(&entered, 0, 0) == 0) return actual;
    bench_bytes bytes;
    const unsigned seq = (unsigned)InterlockedIncrement(&compile_seq);
    if (actual == NULL || actual->error.len != 0 || source == NULL ||
        !bench_payload(actual->code.ptr, actual->code.len, actual->entry, &bytes) ||
        !evidence(L"compile", seq, actual->entry, bytes, source)) {
        fail("compile receipt failed\n", 23);
    }
    publish_stage();
    return actual;
}

/* The same DLL is loaded by tc_loader and later found as the game's private
   compile.dll. Resolve the pinned original next to it, never via PATH. */
static compile_fn resolve_reference(void) {
    HMODULE self = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (const wchar_t*)evidence_dir, &self)) return NULL;
    wchar_t path[MAX_PATH];
    const DWORD len = GetModuleFileNameW(self, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return NULL;
    wchar_t* file = wcsrchr(path, L'\\');
    const wchar_t ref_name[] = L"compile_real.dll";
    if (file == NULL || (size_t)(file + 1 - path) + sizeof ref_name / sizeof(wchar_t) > MAX_PATH)
        return NULL;
    wcscpy(file + 1, ref_name);
    HMODULE real = LoadLibraryW(path);
    return real == NULL ? NULL : (compile_fn)(uintptr_t)GetProcAddress(real, "compile");
}

static BOOL CALLBACK init_reference(PINIT_ONCE once, PVOID parameter, PVOID* context) {
    (void)once;
    (void)parameter;
    (void)context;
    original_compile = resolve_reference();
    return original_compile != NULL;
}

static bool ensure_reference(void) {
    return InitOnceExecuteOnce(&reference_once, init_reference, NULL, NULL) != 0;
}

static int prepare_capture(void) {
    const DWORD len = GetEnvironmentVariableW(L"TC_BENCH_EVIDENCE", evidence_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 64) return TC_START_NO_CONFIG;
    const DWORD attrs = GetFileAttributesW(evidence_dir);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return TC_START_NO_CONFIG;
    if (!ensure_reference()) return TC_START_NO_CONFIG;
    image_base = (uintptr_t)GetModuleHandleW(NULL);
    return image_base ? TC_START_OK : TC_START_BUILD_MISMATCH;
}

static int install_jit_capture(void) {
    forward_hook* jit_hook = NULL;
    void* original = NULL;
    if (forward_hook_install((void*)(image_base + jit_rva), (void*)on_jit,
                             jit_prologue, sizeof jit_prologue, sizeof jit_prologue,
                             &jit_hook, &original) != 0) return TC_START_BUILD_MISMATCH;
    original_jit = (jit_fn)(uintptr_t)original;
    return TC_START_OK;
}

/* A private SDK playtest owns board selection; the recorder must not press
   the Sandbox button a second time. Call on the game thread before opening. */
__declspec(dllexport) int tc_bench_start_capture(void) {
    if (original_jit != NULL) return TC_START_ALREADY_STARTED;
    const int prepared = prepare_capture();
    if (prepared != TC_START_OK) return prepared;
    const int installed = install_jit_capture();
    if (installed != TC_START_OK) return installed;
    InterlockedExchange(&entered, 1);
    publish_stage();
    return TC_START_OK;
}

int tc_facility_main(const tc_config* cfg) {
    (void)cfg;
    const int prepared = prepare_capture();
    if (prepared != TC_START_OK) return prepared;
    const HMODULE engine = GetModuleHandleW(L"game_engine.dll");
    if (engine == NULL) return TC_START_BUILD_MISMATCH;
    const FARPROC button = GetProcAddress(engine, "igInvisibleButton");
    if (button == NULL) return TC_START_BUILD_MISMATCH;
    forward_hook* hook = NULL;
    void* original = NULL;
    if (forward_hook_install((void*)(uintptr_t)button, (void*)on_button,
                             button_prologue, sizeof button_prologue, sizeof button_prologue,
                             &hook, &original) != 0) return TC_START_BUILD_MISMATCH;
    original_button = (button_fn)(uintptr_t)original;
    const int installed = install_jit_capture();
    if (installed != TC_START_OK) {
        forward_hook_disable(hook);
        return installed;
    }
    publish_stage();
    return TC_START_OK;
}
