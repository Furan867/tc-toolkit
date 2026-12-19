/* libcompile_linux.c -- Linux native libcompile.so wrapper for Turing Complete.
 *
 * Exports the exact 7 symbols of Turing Complete's native Linux libcompile.so:
 *   NimMain, NimDestroyGlobals, c_get_memory, c_get_persistent_memory,
 *   c_free_memory, c_jit, compile
 *
 * Forwards non-compile symbols to libcompile_real.so in the same directory.
 * For compile(), reads opt.ini (game dir or TC_TOOLKIT_ROOT) and runs
 * simplexc_compile_with_options(), with automatic fallback to libcompile_real.so.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "simplexc_core.h"

#ifndef TC_TOOLKIT_ROOT
#define TC_TOOLKIT_ROOT "."
#endif

#define TC_EXPORT __attribute__((visibility("default")))

/* Linux System V AMD64 ABI for Nim's compile(src: string, log: bool): CompileResult:
 *   - Result is 40 bytes (> 16) -> returned via hidden sret pointer in %rdi (returned in %rax).
 *   - NimStr is 16 bytes -> passed by value in %rsi (len) and %rdx (ptr).
 *     Character bytes start at ((const char*)ptr) + 8.
 *   - flags is passed in %ecx.
 */
typedef struct {
    int64_t len;
    void* ptr;
} NimStr;

typedef struct {
    int64_t out_len;
    void* out_ptr;
    int64_t entry;
    int64_t err_len;
    void* err_ptr;
} CompileResult;

typedef void (*fn_void_t)(void);
typedef void* (*fn_alloc_t)(int64_t);
typedef void (*fn_free_t)(void*, uint32_t);
typedef void (*fn_jit_t)(void*);
typedef CompileResult (*fn_compile_t)(NimStr, int);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void* g_real_handle = NULL;
static fn_void_t g_real_nim_main = NULL;
static fn_void_t g_real_nim_destroy = NULL;
static fn_alloc_t g_real_get_mem = NULL;
static fn_alloc_t g_real_get_pmem = NULL;
static fn_free_t g_real_free_mem = NULL;
static fn_jit_t g_real_jit = NULL;
static fn_compile_t g_real_compile = NULL;

static char g_self_dir[1024] = {0};
static void* g_prev_blob = NULL;
static uint64_t g_seq = 0;

static void init_self_dir(void) {
    if (g_self_dir[0] != '\0') return;
    Dl_info info;
    if (dladdr((void*)&init_self_dir, &info) && info.dli_fname) {
        const char* slash = strrchr(info.dli_fname, '/');
        if (slash) {
            size_t n = (size_t)(slash - info.dli_fname);
            if (n >= sizeof(g_self_dir)) n = sizeof(g_self_dir) - 1;
            memcpy(g_self_dir, info.dli_fname, n);
            g_self_dir[n] = '\0';
            return;
        }
    }
    strcpy(g_self_dir, ".");
}

static void log_line(const char* fmt, ...) {
    init_self_dir();
    char path[1200];
    snprintf(path, sizeof(path), "%s/tc_simplexc.log", g_self_dir);
    FILE* f = fopen(path, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void ensure_real_locked(void) {
    if (g_real_handle != NULL) return;
    init_self_dir();
    char path[1200];
    snprintf(path, sizeof(path), "%s/libcompile_real.so", g_self_dir);
    g_real_handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!g_real_handle) {
        log_line("[init] dlopen(%s) failed: %s", path, dlerror());
        return;
    }
    g_real_nim_main = (fn_void_t)dlsym(g_real_handle, "NimMain");
    g_real_nim_destroy = (fn_void_t)dlsym(g_real_handle, "NimDestroyGlobals");
    g_real_get_mem = (fn_alloc_t)dlsym(g_real_handle, "c_get_memory");
    g_real_get_pmem = (fn_alloc_t)dlsym(g_real_handle, "c_get_persistent_memory");
    g_real_free_mem = (fn_free_t)dlsym(g_real_handle, "c_free_memory");
    g_real_jit = (fn_jit_t)dlsym(g_real_handle, "c_jit");
    g_real_compile = (fn_compile_t)dlsym(g_real_handle, "compile");
}

static void ensure_real(void) {
    pthread_mutex_lock(&g_lock);
    ensure_real_locked();
    pthread_mutex_unlock(&g_lock);
}

typedef struct {
    int mode; /* 0 = ref, 1 = ours, 2 = ours_with_fallback */
    int stdlib;
    unsigned int opts;
} OptConfig;

static char* trim(char* s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

static int parse_on(const char* v) {
    return strcmp(v, "on") == 0 || strcmp(v, "1") == 0 || strcmp(v, "true") == 0;
}

static OptConfig load_opt_config(void) {
    OptConfig cfg;
    cfg.mode = 2; /* ours_with_fallback */
    cfg.stdlib = 1;
    cfg.opts = SIMPLEXC_HIR_DIVISION_DEMAND | SIMPLEXC_HIR_FOLD_BIT_BROADCASTS |
               SIMPLEXC_HIR_MULTIPLY_DEMAND | SIMPLEXC_HIR_EXCLUSIVE_BUSES |
               SIMPLEXC_DECODER_DISPATCH | SIMPLEXC_HIR_SELECTION_NETWORKS |
               SIMPLEXC_CLUSTERED_DECODER_DISPATCH | SIMPLEXC_HOST_BMI_CODEGEN;

    init_self_dir();
    char paths[2][1200];
    snprintf(paths[0], sizeof(paths[0]), "%s/opt.ini", g_self_dir);
    snprintf(paths[1], sizeof(paths[1]), "%s/opt.ini", TC_TOOLKIT_ROOT);

    FILE* f = NULL;
    for (int i = 0; i < 2; i++) {
        f = fopen(paths[i], "r");
        if (f) break;
    }
    if (!f) return cfg;

    /* Reset opt bits when opt.ini exists so user controls each flag explicitly. */
    cfg.opts = 0;
    char line[512];
    int in_opt = 0;
    while (fgets(line, sizeof(line), f)) {
        char* p = trim(line);
        if (*p == '\0' || *p == ';' || *p == '#') continue;
        if (*p == '[') {
            in_opt = (strncmp(p, "[opt]", 5) == 0);
            continue;
        }
        if (!in_opt) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char* k = trim(p);
        char* v = trim(eq + 1);
        /* Strip trailing inline comment if any. */
        char* semi = strchr(v, ';');
        if (semi) {
            *semi = '\0';
            v = trim(v);
        }
        if (strcmp(k, "compiler") == 0) {
            if (strcmp(v, "ref") == 0) cfg.mode = 0;
            else if (strcmp(v, "ours") == 0) cfg.mode = 1;
            else if (strcmp(v, "ours_with_fallback") == 0) cfg.mode = 2;
        } else if (strcmp(k, "stdlib") == 0) {
            cfg.stdlib = parse_on(v);
        } else if (strcmp(k, "division_demand") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_HIR_DIVISION_DEMAND;
        } else if (strcmp(k, "fold_bit_broadcasts") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_HIR_FOLD_BIT_BROADCASTS;
        } else if (strcmp(k, "multiply_demand") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_HIR_MULTIPLY_DEMAND;
        } else if (strcmp(k, "exclusive_buses") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_HIR_EXCLUSIVE_BUSES;
        } else if (strcmp(k, "decoder_dispatch") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_DECODER_DISPATCH;
        } else if (strcmp(k, "selection_networks") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_HIR_SELECTION_NETWORKS;
        } else if (strcmp(k, "clustered_decoder_dispatch") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_CLUSTERED_DECODER_DISPATCH;
        } else if (strcmp(k, "host_bmi_codegen") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_HOST_BMI_CODEGEN;
        } else if (strcmp(k, "recover_bit_lanes") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_RECOVER_BIT_LANES;
        } else if (strcmp(k, "field_dispatch") == 0 && parse_on(v)) {
            cfg.opts |= SIMPLEXC_FIELD_DISPATCH;
        }
    }
    fclose(f);
    return cfg;
}

static const char* find_stdlib_path(char* buf, size_t cap) {
    init_self_dir();
    snprintf(buf, cap, "%s/stdlib_prefix.si", g_self_dir);
    FILE* f = fopen(buf, "r");
    if (f) {
        fclose(f);
        return buf;
    }
    snprintf(buf, cap, "%s/simplexc/corpus/stdlib_prefix.si", TC_TOOLKIT_ROOT);
    f = fopen(buf, "r");
    if (f) {
        fclose(f);
        return buf;
    }
    return NULL;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

TC_EXPORT void NimMain(void) {
    /* libcompile_real.so runs NimMain via its ELF .init_array on dlopen;
     * calling g_real_nim_main() again triggers Nim's "Only call init once" assert. */
    ensure_real();
}

TC_EXPORT void NimDestroyGlobals(void) {
    ensure_real();
    if (g_real_nim_destroy) g_real_nim_destroy();
}

TC_EXPORT void* c_get_memory(int64_t size) {
    ensure_real();
    return g_real_get_mem ? g_real_get_mem(size) : NULL;
}

TC_EXPORT void* c_get_persistent_memory(int64_t size) {
    ensure_real();
    return g_real_get_pmem ? g_real_get_pmem(size) : NULL;
}

TC_EXPORT void c_free_memory(void* ptr, uint32_t size) {
    ensure_real();
    if (g_real_free_mem) g_real_free_mem(ptr, size);
}

TC_EXPORT void c_jit(void* addr) {
    ensure_real();
    if (g_real_jit) {
        g_real_jit(addr);
    } else if (addr) {
        ((void (*)(void))addr)();
    }
}

TC_EXPORT CompileResult compile(NimStr src, int flags) {
    ensure_real();
    OptConfig cfg = load_opt_config();

    pthread_mutex_lock(&g_lock);
    uint64_t seq = ++g_seq;
    if (g_prev_blob) {
        simplexc_free(g_prev_blob);
        g_prev_blob = NULL;
    }
    pthread_mutex_unlock(&g_lock);

    const char* src_bytes = (src.len > 0 && src.ptr != NULL) ? ((const char*)src.ptr + 8) : "";
    const int64_t src_len = (src.len > 0 && src.ptr != NULL) ? src.len : 0;

    if (cfg.mode == 0) {
        double t0 = now_ms();
        CompileResult r = g_real_compile ? g_real_compile(src, flags) : (CompileResult){0};
        log_line("#%llu impl=ref src=%lld out=%lld entry=0x%llx ms=%.1f",
                 (unsigned long long)seq, (long long)src_len, (long long)r.out_len,
                 (unsigned long long)r.entry, now_ms() - t0);
        return r;
    }

    char stdlib_buf[1200];
    const char* stdlib_path = cfg.stdlib ? find_stdlib_path(stdlib_buf, sizeof(stdlib_buf)) : NULL;

    double t0 = now_ms();
    void* blob = NULL;
    long long out_len = 0;
    long long out_entry = 0;
    const char* err = simplexc_compile_with_options(src_bytes, (long long)src_len, stdlib_path,
                                                    cfg.opts, &blob, &out_len, &out_entry);
    double elapsed = now_ms() - t0;

    if (err == NULL && blob != NULL) {
        pthread_mutex_lock(&g_lock);
        g_prev_blob = blob;
        pthread_mutex_unlock(&g_lock);

        CompileResult r;
        r.out_len = out_len;
        r.out_ptr = blob;
        r.entry = out_entry;
        r.err_len = 0;
        r.err_ptr = NULL;
        log_line("#%llu impl=ours opts=0x%x src=%lld out=%lld entry=0x%llx ms=%.1f",
                 (unsigned long long)seq, cfg.opts, (long long)src_len, (long long)out_len,
                 (unsigned long long)out_entry, elapsed);
        return r;
    }

    const char* detail = simplexc_last_error();
    if (cfg.mode == 2 && g_real_compile && (err == NULL || strcmp(err, "UserError") != 0)) {
        CompileResult r = g_real_compile(src, flags);
        log_line("#%llu impl=fallback kind=%s src=%lld ms=%.1f detail=%s",
                 (unsigned long long)seq, err ? err : "null", (long long)src_len, elapsed,
                 detail ? detail : "");
        return r;
    }

    log_line("#%llu impl=ours_failed kind=%s src=%lld ms=%.1f detail=%s",
             (unsigned long long)seq, err ? err : "null", (long long)src_len, elapsed,
             detail ? detail : "");
    return g_real_compile ? g_real_compile(src, flags) : (CompileResult){0};
}
