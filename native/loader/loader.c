/* tc_loader：把产品 dll 注入目标游戏，再远端调用它的入口 `tc_facility_main`（facility_host.h）。
 *
 * 为什么只有这里能写别人的进程：写目标进程内存 / 改线程上下文只允许出现在 `native/loader/`
 * （spec §5.1）；`libs/winmem.py` 保持只读，`native/forward/` 不认识进程外的世界。
 *
 * 三条路（spec §5.1）：
 *   --exe  ：CreateProcess(CREATE_SUSPENDED) → 注入 → tc_facility_main → ResumeThread（游戏还没跑起来，
 *            注入期间主线程挂着，天然满足「全线程暂停」）。
 *   --pid  ：先暂停目标进程的全部线程 → 注入 → tc_facility_main → 恢复。
 *   都不给 ：按进程名自动找正在运行的游戏，然后走 --pid 那条（`--dll` 单独可用）。
 *
 * 注入手段是 CreateRemoteThread(LoadLibraryW)：一段路径写进目标进程，让目标自己的加载器去加载。
 * 初始化是第二个远程线程，起调地址 = 目标进程里该 dll 的**模块基址** + 本进程量出来的 **RVA**。
 * 基址从目标进程的模块表里查，不能拿远程线程退出码当基址（那是 LoadLibraryW 返回值截成 32 位，
 * 64 位进程装不下）；RVA 由「本进程 LoadLibrary + GetProcAddress 后减去本地基址」得到。
 * 两样都不硬编码偏移 —— 硬编码会在每次重编 / 游戏更新后静默调到别的地方。
 *
 * 产品表不由 loader 读：跨进程指针解引用不了，入口在**目标进程内**自己列产品（spec §5）。
 *
 * 「注入成功」与「设施起来了」是两件事，退出码分开报（见 TC_EXIT_*）：前者只说 dll 在目标进程里，
 * 后者才说初始化契约兑现了（spec §9 不静默降级）。
 */
#include <windows.h>
#include <tlhelp32.h>

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* 只为常量（导出名、管道名）：loader 不链设施，入口是按名字 GetProcAddress 找的。
   相对路径是因为 native/CMakeLists.txt 没给 tc_loader 加设施 include 目录。 */
#include "../facility/include/agent.h"
/* `tc_config` / `tc_start_result`：远端参数要按它的字段布局拼内存，返回码要按那组值翻成人话。 */
#include "../facility/include/facility_host.h"
/* 管道名模板：与外部程序共享的线上契约，不在 `agent.h`（那个头只管导出名）。 */
#include "../facility/include/facility_wire.h"

#define TC_EXIT_OK 0
#define TC_EXIT_FAILED 1
#define TC_EXIT_USAGE 2
/* 注入成功但 tc_facility_main 没起来：与「注入失败」分开，否则调用方会把两者读成同一件事。 */
#define TC_EXIT_INJECTED_NOT_STARTED 3
/* 暂停窗口里最多接住这么多线程：Turing Complete 是十几个，256 是给「参数给错、指到别的进程」
   留的余量 —— 接不住就明说失败，不静默只暂停一部分（那等于没暂停）。 */
#define TC_MAX_TARGET_THREADS 256

/* 等远程 `tc_facility_main` 的上限。不能无限等，理由见 start_facility 里那段注释。
   15 秒足够：实测 `--exe` 路径 14 步走完不到 1 秒，--dll 路径的超时全是卡在线程退出上。 */
#define TC_REMOTE_START_TIMEOUT_MS 15000u

/* 自动找游戏用的进程名：STEAM 上就是这个名字，找不到时 loader 会列出名字带 Turing 的进程当候选。 */
#define TC_GAME_EXE_NAME "Turing Complete.exe"
/* 自动找 / 列候选时最多接住这么多个进程：同名进程不该有多个，超了就当「多到分不清」报错。 */
#define TC_MAX_PROCESS_MATCHES 16

/* 一次「注入 + 启动」请求：--exe / --pid / 自动找只差进程是怎么来的，剩下走同一条。 */
typedef struct {
    const char* dll_ansi;    /* 注入用的绝对路径（ANSI：打印与模块表比对用） */
    const wchar_t* dll_wide; /* 同一个路径的 UTF-16：注入的 LoadLibraryW 与本地量 RVA 都吃它 */
    const char* cfg_option;  /* --cfg 原始值；NULL = 用 tmp/agent/<pid>_<starttime>/ 缺省 */
    int inject_only;         /* 非 0 = 只注入，不调 tc_facility_main */
} agent_deploy;

static void print_usage(FILE* out) {
    fputs("用法：\n"
          "  tc_loader --dll <产品 dll> [--cfg <路径>] [--inject-only]\n"
          "      按进程名自动找正在运行的 " TC_GAME_EXE_NAME "，暂停它的全部线程，\n"
          "      注入 dll，调 " AGENT_START_NAME "，再恢复。\n"
          "  tc_loader --pid <PID> --dll <产品 dll> [--cfg <路径>] [--inject-only]\n"
          "      注入已运行的进程：先暂停它的全部线程，注入，调 " AGENT_START_NAME "，再恢复。\n"
          "  tc_loader --exe <游戏 exe> --dll <产品 dll> [--cfg <路径>] [--inject-only]\n"
          "      以 CREATE_SUSPENDED 启动 exe，注入 dll，调 " AGENT_START_NAME "，再 ResumeThread。\n"
          "  tc_loader --help\n"
          "\n"
          "  --cfg <路径>   " AGENT_START_NAME " 的面包屑文件（不会自动建文件，只建父目录）。\n"
          "                 缺省：<当前目录>\\tmp\\agent\\<pid>_<starttime>\\agent_start.txt，\n"
          "                 starttime 是目标进程的启动时间（与 libs/paths.agent_dir 同一含义）。\n"
          "                 路径一律转成绝对路径再写进目标进程：它的当前目录与本进程不同。\n"
          "  --inject-only  只注入 dll，不调 " AGENT_START_NAME "（排查「加载得进、起不来」时用）。\n"
          "\n"
          "退出码：0 成功；1 注入失败（含 cfg 路径建不出来 / 没找到游戏，打印原因）；2 参数错误；\n"
          "        3 已注入但 " AGENT_START_NAME " 未启动（地址解析失败或设施返回非 0）—— 这不等同于没注入。\n",
          out);
}

/* 系统消息走 W 版再转 UTF-8：本文件的中文字面量就是 UTF-8，A 版拿到的是控制台的 ANSI 代码页，
   两者混在一行里必然一边是乱码。FormatMessage 的文本自带尾部 CRLF，转出来时剪掉，免得空行。 */
static void print_win32_error(const char* what, DWORD error) {
    wchar_t* wide = NULL;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, error, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                             (LPWSTR)&wide, 0, NULL);
    if (n == 0 || wide == NULL) {
        fprintf(stderr, "%s 失败：Win32 错误 %lu\n", what, (unsigned long)error);
        return;
    }
    while (n > 0 && (wide[n - 1] == L'\n' || wide[n - 1] == L'\r')) wide[--n] = L'\0';

    char text[1024];
    int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, (int)sizeof text, NULL, NULL);
    LocalFree(wide);
    if (bytes <= 0) {
        fprintf(stderr, "%s 失败：Win32 错误 %lu\n", what, (unsigned long)error);
        return;
    }
    fprintf(stderr, "%s 失败：Win32 错误 %lu —— %s\n", what, (unsigned long)error, text);
}

/* `--name value`：缺值时打一行原因 + 用法并返回 0。 */
static int take_option(int argc, char** argv, int* index, const char** out) {
    if (*index + 1 >= argc) {
        fprintf(stderr, "参数 %s 后面缺值\n", argv[*index]);
        print_usage(stderr);
        return 0;
    }
    *out = argv[++(*index)];
    return 1;
}

static int usage_error(const char* reason) {
    fprintf(stderr, "%s\n", reason);
    print_usage(stderr);
    return TC_EXIT_USAGE;
}

/* Windows 的 `long` 就是 32 位，strtoul 的结果能直接进 DWORD。 */
static int parse_pid(const char* text, DWORD* out) {
    char* end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value == 0) return 0;
    *out = (DWORD)value;
    return 1;
}

/* 把 dll 路径变成目标进程能用的形态：绝对路径 + UTF-16。
   绝对路径是必须的 —— 目标进程的当前目录与本进程不同，相对的 dll 路径会在它那边解析成别的东西；
   宽字符是因为注入调的就是 LoadLibraryW（ANSI 版还要多绕一层编码转换）。 */
static int resolve_dll_path(const char* dll, char* abs_ansi, wchar_t* abs_wide) {
    DWORD n = GetFullPathNameA(dll, MAX_PATH, abs_ansi, NULL);
    if (n == 0 || n >= MAX_PATH) {
        /* 返回 0 = 失败；返回 ≥ MAX_PATH = 缓冲区不够（v1 不处理超长路径）。 */
        print_win32_error("GetFullPathNameA", GetLastError());
        return 0;
    }
    if (GetFileAttributesA(abs_ansi) == INVALID_FILE_ATTRIBUTES) {
        print_win32_error("GetFileAttributesA", GetLastError());
        return 0;
    }
    if (MultiByteToWideChar(CP_ACP, 0, abs_ansi, -1, abs_wide, MAX_PATH) <= 0) {
        print_win32_error("MultiByteToWideChar", GetLastError());
        return 0;
    }
    return 1;
}

/* 目标进程的启动时间（Unix 秒）。缺省 cfg 目录 `tmp/agent/<pid>_<starttime>/` 里的 starttime 用它，
   与 Python 侧 libs/paths.agent_dir 是同一个含义：PID 会被复用，只有 (pid, starttime) 才能
   唯一确定一次加载。 */
static int query_process_start_time(DWORD pid, long long* out_seconds) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == NULL) {
        print_win32_error("OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)", GetLastError());
        return 0;
    }
    FILETIME creation, exit_time, kernel_time, user_time;
    BOOL ok = GetProcessTimes(process, &creation, &exit_time, &kernel_time, &user_time);
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(process);
    if (!ok) {
        print_win32_error("GetProcessTimes", error);
        return 0;
    }
    /* FILETIME = 1601-01-01 起的 100 ns 计数：换成 Unix 秒要除魔数再减这 11644473600 秒。 */
    ULARGE_INTEGER value;
    value.LowPart = creation.dwLowDateTime;
    value.HighPart = creation.dwHighDateTime;
    *out_seconds = (long long)(value.QuadPart / 10000000ULL) - 11644473600LL;
    return 1;
}

/* 递归建目录（参数是绝对路径，本地盘）。CreateDirectoryA 一次只建一层，所以从盘符后逐层建；
   「已存在」不算错 —— 重复注入、或用户先手动建过都会走到这里。 */
static int ensure_directory_tree(char* dir) {
    size_t len = strlen(dir);
    /* 从 "X:\" 之后开始：盘符根不可能缺，CreateDirectoryA 也不会接受它。 */
    for (size_t i = 3; i < len; ++i) {
        if (dir[i] != '\\') continue;
        dir[i] = '\0';
        if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
            print_win32_error("CreateDirectoryA", GetLastError());
            dir[i] = '\\';
            return 0;
        }
        dir[i] = '\\';
    }
    if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        print_win32_error("CreateDirectoryA", GetLastError());
        return 0;
    }
    return 1;
}

/* 面包屑路径：--cfg 原样取绝对路径，缺省是 <当前目录>\tmp\agent\<pid>_<starttime>\agent_start.txt。
   父目录在这里建好 —— 设施只管写文件，不自己猜 tmp/（spec §5.3）。 */
static int prepare_cfg_path(const char* cfg_option, DWORD pid, char* out, size_t cap) {
    if (cfg_option != NULL) {
        DWORD n = GetFullPathNameA(cfg_option, (DWORD)cap, out, NULL);
        if (n == 0 || (size_t)n >= cap) {
            print_win32_error("GetFullPathNameA(--cfg)", GetLastError());
            return 0;
        }
    } else {
        long long start_time = 0;
        if (!query_process_start_time(pid, &start_time)) return 0;

        char cwd[MAX_PATH];
        DWORD n = GetCurrentDirectoryA((DWORD)sizeof cwd, cwd);
        if (n == 0 || (size_t)n >= sizeof cwd) {
            print_win32_error("GetCurrentDirectoryA", GetLastError());
            return 0;
        }
        int written = snprintf(out, cap, "%s\\tmp\\agent\\%lu_%lld\\agent_start.txt", cwd,
                               (unsigned long)pid, start_time);
        if (written < 0 || (size_t)written >= cap) {
            fprintf(stderr, "cfg 路径超过 %zu 字节，装不下（用 --cfg 给一条短的）\n", cap);
            return 0;
        }
    }

    /* 切出父目录交给 ensure_directory_tree；切完必须放回去，后面还要拿整条路径写进目标进程。 */
    char* last_sep = strrchr(out, '\\');
    if (last_sep == NULL || last_sep == out) {
        fprintf(stderr, "cfg 路径没有父目录：%s\n", out);
        return 0;
    }
    *last_sep = '\0';
    int ok = ensure_directory_tree(out);
    *last_sep = '\\';
    return ok;
}

/* 注入 = 在目标进程里分配一段内存放 dll 路径，再开一个远程线程执行 LoadLibraryW(那段路径)。
   调用方负责「目标进程此刻没有别的线程正在跑业务代码」（启动路径靠 CREATE_SUSPENDED，
   attach 路径靠暂停全部线程）。成功返回 TC_EXIT_OK。 */
static int inject_dll(DWORD pid, const agent_deploy* req) {
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                     PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                                 FALSE, pid);
    if (process == NULL) {
        print_win32_error("OpenProcess", GetLastError());
        return TC_EXIT_FAILED;
    }

    int rc = TC_EXIT_FAILED;
    SIZE_T size = (wcslen(req->dll_wide) + 1) * sizeof(wchar_t);
    LPVOID remote_path = VirtualAllocEx(process, NULL, size, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
    if (remote_path == NULL) {
        print_win32_error("VirtualAllocEx", GetLastError());
        goto done;
    }

    if (!WriteProcessMemory(process, remote_path, req->dll_wide, size, NULL)) {
        print_win32_error("WriteProcessMemory", GetLastError());
        goto done;
    }

    /* kernel32 里一定有 LoadLibraryW；让目标进程自己去加载，这是标准做法。
       不能在本进程里包一层同签名的壳再把壳的地址传过去：远程线程的入口必须是**目标进程**里
       存在的代码，而 kernel32 在两边是同一个基址。 */
    FARPROC load_library =
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    if (load_library == NULL) {
        print_win32_error("GetProcAddress(LoadLibraryW)", GetLastError());
        goto done;
    }

    /* LoadLibraryW 是 HMODULE(*)(LPCWSTR)，LPTHREAD_START_ROUTINE 是 DWORD(*)(LPVOID)：直接强转
       是「在不兼容的函数类型间转换」，-Wextra 里就是 -Wcast-function-type。走一趟 uintptr_t
       只搬运地址数值 —— Win64 上两者同一套调用约定、同一宽度，语义不变。 */
    LPTHREAD_START_ROUTINE remote_main = (LPTHREAD_START_ROUTINE)(uintptr_t)load_library;
    HANDLE thread = CreateRemoteThread(process, NULL, 0, remote_main, remote_path, 0, NULL);
    if (thread == NULL) {
        print_win32_error("CreateRemoteThread", GetLastError());
        goto done;
    }

    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) {
        print_win32_error("WaitForSingleObject", GetLastError());
        CloseHandle(thread);
        goto done;
    }

    /* 远程线程的退出码 = LoadLibraryW 的返回值被截成 32 位：0 = 加载失败。失败原因在**目标进程**
       里（常见 126 找不到依赖、193 位数不匹配、被安全软件拦），本进程的 GetLastError 拿不到它；
       也不拿这个 32 位值去报模块基址 —— 64 位进程里基址装不进 DWORD。 */
    DWORD exit_code = 0;
    if (!GetExitCodeThread(thread, &exit_code)) {
        print_win32_error("GetExitCodeThread", GetLastError());
        CloseHandle(thread);
        goto done;
    }
    CloseHandle(thread);

    if (exit_code == 0) {
        fprintf(stderr,
                "注入失败：目标进程里的 LoadLibraryW 返回 NULL（pid=%lu dll=%s）\n"
                "  常见原因：dll 依赖的库找不到（错误 126）、位数不匹配（193）、被安全软件拦。\n",
                (unsigned long)pid, req->dll_ansi);
        goto done;
    }

    printf("已注入 pid=%lu dll=%s\n", (unsigned long)pid, req->dll_ansi);
    rc = TC_EXIT_OK;

done:
    if (remote_path != NULL) VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
    CloseHandle(process);
    return rc;
}

/* 返回码定义在 facility.h 的 `tc_start_result`（单一来源）；这里只把数值翻成一句英文，不另立一套码。
   英文而不是中文：这组码要给日志与外部工具看，翻译成中文反而让两边对不上。 */
static const char* start_result_text(DWORD code) {
    switch (code) {
    case TC_START_OK: return "TC_START_OK";
    case TC_START_NO_CONFIG: return "TC_START_NO_CONFIG: cfg is NULL";
    case TC_START_ALREADY_STARTED:
        return "TC_START_ALREADY_STARTED: this dll instance has already been started";
    case TC_START_BUILD_MISMATCH:
        return "TC_START_BUILD_MISMATCH: PE build identity differs (not the same exe)";
    case TC_START_IPC:
        return "TC_START_IPC: named pipe could not be opened; no hook installed";
    case TC_START_PRODUCTS: return "TC_START_PRODUCTS: product table could not be read";
    case TC_START_BREADCRUMB:
        return "TC_START_BREADCRUMB: breadcrumb could not be written (Win32 error is in the target)";
    default: return "unknown tc_start_result value";
    }
}

/* 目标进程模块表的快照。ERROR_BAD_LENGTH 是文档里写明的竞态（快照期间模块表在变）：
   重试几次，别把竞态报成「注入失败」。 */
static HANDLE open_module_snapshot(DWORD pid) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snapshot != INVALID_HANDLE_VALUE) return snapshot;
        if (GetLastError() != ERROR_BAD_LENGTH) break;
        Sleep(10);
    }
    print_win32_error("CreateToolhelp32Snapshot(模块)", GetLastError());
    return INVALID_HANDLE_VALUE;
}

/* 注入后去目标进程的模块表里找这个 dll 的基址：远程线程的退出码是 LoadLibraryW 返回值截成 32 位，
   64 位进程里装不下基址，所以基址不能从那里拿。按**完整路径**比 —— 同名 dll 从别的目录
   也被加载过时，比文件名会认错模块。 */
static int find_module_base(DWORD pid, const char* dll_ansi, uintptr_t* out_base) {
    HANDLE snapshot = open_module_snapshot(pid);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;

    int found = 0;
    MODULEENTRY32 entry;
    ZeroMemory(&entry, sizeof entry);
    entry.dwSize = sizeof entry;
    if (Module32First(snapshot, &entry)) {
        do {
            if (lstrcmpiA(entry.szExePath, dll_ansi) != 0) continue;
            *out_base = (uintptr_t)entry.modBaseAddr;
            found = 1;
            break;
        } while (Module32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);

    if (!found) {
        fprintf(stderr, "注入后没在目标进程的模块表里找到 %s（pid=%lu）\n", dll_ansi,
                (unsigned long)pid);
    }
    return found;
}

/* tc_facility_main 的 RVA 只能在本进程里量：把同一个 dll 加载进来，按导出名取地址，再减去本地模块基址。
   远端地址 = 远端模块基址 + 这个 RVA，不硬编码偏移 —— 硬编码会在每次重编 / 游戏更新后静默
   调到别的地方（spec §5.1 「不猜地址」）。 */
static int resolve_entry_offset(const wchar_t* dll_wide, uintptr_t* out_offset) {
    HMODULE module = LoadLibraryW(dll_wide);
    if (module == NULL) {
        print_win32_error("LoadLibraryW（本进程量 RVA）", GetLastError());
        return 0;
    }

    int ok = 0;
    FARPROC start = GetProcAddress(module, AGENT_START_NAME);
    if (start == NULL) {
        print_win32_error("GetProcAddress(" AGENT_START_NAME ")", GetLastError());
    } else {
        /* 指针减指针跨了两个对象，严格说是 UB；转成 uintptr_t 再减就只剩数值差。 */
        *out_offset = (uintptr_t)start - (uintptr_t)module;
        ok = 1;
    }

    /* 量完就卸：本进程不需要它，留着只会多一个同名 dll 的句柄。 */
    FreeLibrary(module);
    return ok;
}

/* 在 cfg 同目录写一个小文件（现在只有 `agent.pipe`）：位置约定是「目录由 loader 决定并
   写进 cfg」，设施只按 cfg 的目录去找，不去猜 tmp/（spec §5.3）。
   不写换行：Python 侧会 strip，设施自己会去首尾空白。 */
static int write_file_beside_cfg(const char* cfg_path, const char* name, const char* data) {
    const char* slash = strrchr(cfg_path, '\\');
    if (slash == NULL) {
        fprintf(stderr, "cfg 路径没有父目录，写不了 %s：%s\n", name, cfg_path);
        return 0;
    }
    char path[MAX_PATH];
    size_t dir_len = (size_t)(slash - cfg_path) + 1;
    size_t name_len = strlen(name);
    if (dir_len + name_len + 1 > sizeof path) {
        fprintf(stderr, "cfg 目录太长，放不下 %s：%s\n", name, cfg_path);
        return 0;
    }
    memcpy(path, cfg_path, dir_len);
    memcpy(path + dir_len, name, name_len + 1);

    size_t len = strlen(data);
    HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        char what[64];
        snprintf(what, sizeof what, "CreateFileA(%s)", name);
        print_win32_error(what, GetLastError());
        return 0;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(file, data, (DWORD)len, &written, NULL);
    /* CloseHandle 成功时不动 GetLastError，但失败时会盖掉 —— 先把要报的那个接住。 */
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(file);
    if (!ok || written != (DWORD)len) {
        char what[64];
        snprintf(what, sizeof what, "WriteFile(%s)", name);
        SetLastError(error);
        print_win32_error(what, error);
        return 0;
    }
    return 1;
}

/* 在 cfg 同目录写 `agent.pipe`：外部连接端只从这里发现管道名。 */
static int write_pipe_discovery(const char* cfg_path, DWORD pid) {
    char pipe_name[128];
    int n = snprintf(pipe_name, sizeof pipe_name, AGENT_PIPE_NAME_FMT, (unsigned long)pid);
    if (n <= 0 || (size_t)n >= sizeof pipe_name) return 0;
    return write_file_beside_cfg(cfg_path, "agent.pipe", pipe_name);
}

/* 设施在第 14 步写面包屑。它写了就说明 14 步跑完了 —— 即使远程线程退不出去，功能也是好的。
   为什么要看这个话题：全线程暂停期间远程线程退出要拿 loader 锁，而锁被暂停的线程持有，
   于是等待永远不醒。不把这种情况当失败，是因为失败和成功的区别在功能上很清楚。 */
static int breadcrumb_written(const char* cfg_path) {
    char dir[MAX_PATH];
    snprintf(dir, sizeof dir, "%s", cfg_path);
    char* sep = strrchr(dir, '\\');
    char* sep2 = strrchr(dir, '/');
    if (sep2 != NULL && (sep == NULL || sep2 > sep)) sep = sep2;
    char path[MAX_PATH];
    int n = 0;
    if (sep != NULL) {
        n = snprintf(path, sizeof path, "%.*s\\facility_start.txt", (int)(sep - dir), dir);
    } else {
        n = snprintf(path, sizeof path, "facility_start.txt");
    }
    if (n <= 0 || (size_t)n >= sizeof path) return 0;
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &info)) return 0;
    return info.nFileSizeLow > 0;
}

/* `TC_START_NO_CONFIG` 只说设施读到的 cfg 是 NULL —— 那说明「我们写过去的」与「它读到的」不是同一份
   东西，光看返回码分不清是哪个字段。所以把远端的 `tc_config` 读回来打一遍；cfg_path 不为 NULL 时再
   顺着它读前 64 字节，指针指错地方时当场就能看出来，不用再猜。 */
static void dump_remote_config(HANDLE process, LPVOID remote_cfg) {
    tc_config seen;
    SIZE_T got = 0;
    if (!ReadProcessMemory(process, remote_cfg, &seen, sizeof seen, &got)) {
        print_win32_error("ReadProcessMemory(tc_config)", GetLastError());
        return;
    }
    fprintf(stderr,
            "  远端 tc_config @0x%llx（读回 %llu 字节）：cfg 指针 0x%llx / cfg_path 0x%llx / "
            "flags 0x%x\n",
            (unsigned long long)(uintptr_t)remote_cfg, (unsigned long long)got,
            (unsigned long long)(uintptr_t)remote_cfg,
            (unsigned long long)(uintptr_t)seen.cfg_path, seen.flags);

    if (seen.cfg_path == NULL) {
        fprintf(stderr, "  cfg_path 是 NULL：指针字段没到达目标进程。\n");
        return;
    }

    /* 非可打印字符换成 '.'：指到别的地方时这里会是一屏乱码，看着不像路径，一眼能分辨。 */
    char text[65];
    SIZE_T path_got = 0;
    if (!ReadProcessMemory(process, seen.cfg_path, text, sizeof text - 1, &path_got)) {
        print_win32_error("ReadProcessMemory(cfg_path)", GetLastError());
        return;
    }
    if (path_got > sizeof text - 1) path_got = sizeof text - 1;
    text[path_got] = '\0';
    for (char* p = text; *p != '\0'; ++p) {
        if (!isprint((unsigned char)*p)) *p = '.';
    }
    fprintf(stderr, "  cfg_path 前 %llu 字节：%s\n", (unsigned long long)path_got, text);
}

/* 在目标进程里开一个线程调 `tc_facility_main`（AGENT_START_NAME）：远程线程的退出码就是它返回的 int
   截成 32 位。
   远端参数是一份 `tc_config`（facility.h）：里面有一个 `const char*`，必须在**目标进程**里指到目标
   进程里那段字符串。所以整块按远端布局拼好（结构在前，path 紧跟在后，指针字段写远端地址）
   一次性写过去，而不是先写结构再单独打补丁指针。
   `flags` 现在没有定义的位，传 0。远端 `tc_config` 在调用返回后释放：设施自己拷一份（§7 第 2 步）。 */
static int start_facility(DWORD pid, uintptr_t remote_start, uintptr_t module_base,
                          const char* cfg_path) {
    /* PROCESS_VM_READ 只为 dump_remote_config 里那次读回：设施报 NO_CONFIG 时要看得见它读到的字段。 */
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE |
                                     PROCESS_VM_READ,
                                FALSE, pid);
    if (process == NULL) {
        print_win32_error("OpenProcess(" AGENT_START_NAME ")", GetLastError());
        return 0;
    }

    int started = 0;
    SIZE_T path_size = strlen(cfg_path) + 1;
    SIZE_T block_size = sizeof(tc_config) + path_size;
    LPVOID remote_cfg = VirtualAllocEx(process, NULL, block_size, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
    if (remote_cfg == NULL) {
        print_win32_error("VirtualAllocEx(tc_config)", GetLastError());
        goto done;
    }

    unsigned char* block = calloc(1, block_size);
    if (block == NULL) {
        fprintf(stderr, "内存不足：拼远端 tc_config 需要 %llu 字节\n",
                (unsigned long long)block_size);
        goto done;
    }
    tc_config local_cfg;
    local_cfg.cfg_path = (const char*)((uintptr_t)remote_cfg + sizeof(tc_config));
    local_cfg.flags = 0;
    memcpy(block, &local_cfg, sizeof local_cfg);
    memcpy(block + sizeof(tc_config), cfg_path, path_size);
    BOOL written = WriteProcessMemory(process, remote_cfg, block, block_size, NULL);
    free(block);
    if (!written) {
        print_win32_error("WriteProcessMemory(tc_config)", GetLastError());
        goto done;
    }

    printf("%s 远端地址 0x%llx（模块基址 0x%llx + RVA 0x%llx）\n", AGENT_START_NAME,
           (unsigned long long)remote_start, (unsigned long long)module_base,
           (unsigned long long)(remote_start - module_base));

    HANDLE thread = CreateRemoteThread(process, NULL, 0, (LPTHREAD_START_ROUTINE)remote_start,
                                       remote_cfg, 0, NULL);
    if (thread == NULL) {
        print_win32_error("CreateRemoteThread(" AGENT_START_NAME ")", GetLastError());
        goto done;
    }
    /* 不能写 INFINITE：实测远程线程会在退出路径上卡住（`tc_facility_main` 已经返回、面包屑都写了，
       线程却退不出去——典型是 loader 锁被暂停中的线程持有）。那时等待不会被唤醒，外面的人只能 kill
       本进程，而 kill 掉 loader 就没人去恢复目标进程的线程 —— 整进程就冻在那里。
       超时后必须走 done: 先把线程恢复，目标至少还能用。 */
    DWORD started_in = WaitForSingleObject(thread, TC_REMOTE_START_TIMEOUT_MS);
    if (started_in != WAIT_OBJECT_0) {
        CloseHandle(thread);
        /* 那块远端内存不释放：卡住的线程可能还在用它，泄漏几百字节换一次干净收尾值得。 */
        remote_cfg = NULL;
        /* 面包屑写了 = 14 步跑完了。这时线程退不出去只是 loader 锁的副作用，不去当它失败：
           否则每次往已运行的游戏里注入都要白等一轮超时，还把好设施报成未启动。 */
        if (breadcrumb_written(cfg_path)) {
            printf("%s 已跑完（面包屑已写），但远程线程在全线程暂停窗口里退不出去：\n"
                   "  这不是失败。下一个调用方（--dll/--pid）注入时会提前发现管道已存在。\n",
                   AGENT_START_NAME);
            if (!write_pipe_discovery(cfg_path, pid)) goto done;
            printf("已启动设施 pid=%lu cfg=%s\n", (unsigned long)pid, cfg_path);
            started = 1;
            goto done;
        }
        fprintf(stderr, "%s 迟迟未返回（等了 %lu ms）且未写面包屑：注入失败。\n",
                AGENT_START_NAME, (unsigned long)TC_REMOTE_START_TIMEOUT_MS);
        goto done;
    }
    DWORD exit_code = 0;
    if (!GetExitCodeThread(thread, &exit_code)) {
        print_win32_error("GetExitCodeThread(" AGENT_START_NAME ")", GetLastError());
        CloseHandle(thread);
        goto done;
    }
    CloseHandle(thread);

    if (exit_code != (DWORD)TC_START_OK) {
        fprintf(stderr, "%s 返回 %lu（%s）：pid=%lu cfg=%s\n", AGENT_START_NAME,
                (unsigned long)exit_code, start_result_text(exit_code), (unsigned long)pid,
                cfg_path);
        if (exit_code == (DWORD)TC_START_NO_CONFIG) dump_remote_config(process, remote_cfg);
        goto done;
    }

    if (!write_pipe_discovery(cfg_path, pid)) goto done;
    printf("已启动设施 pid=%lu cfg=%s\n", (unsigned long)pid, cfg_path);
    started = 1;

done:
    if (remote_cfg != NULL) VirtualFreeEx(process, remote_cfg, 0, MEM_RELEASE);
    CloseHandle(process);
    return started;
}

/* 目标进程里是否已经有设施在跑。
 *
 * 判据是它启动时建的命名管道（名字与 facility_wire.h 的 AGENT_PIPE_NAME_FMT 同源，本文件已用它写
 * 发现文件）。**不用互斥量之类运行时同步原语**：这里不是并发场景，没有谁会和谁同时注入，
 * 注入前查一次就够。实测两个都带设施的 dll 注进同一进程后 pump 从 1800 次/秒飙到 24 万次/秒、
 * UI 失去响应（spec §3），所以这件事要在源头拒，不是出了事再修。
 *
 * `WaitNamedPipe(0)` 只探测「有没有实例可用」，**不建立连接** —— 碰了一下就跑，不会打扰
 * 正在服务的 agent。ERROR_SEM_TIMEOUT 表示管道存在但忙，那也算已有 agent。
 * 探测本身出错（名字构造失败、其他 Win32 错误）一律当「没有」：不能因为探测失败就拒绝注入。 */
static int facility_present(DWORD pid) {
    char name[128];
    int n = snprintf(name, sizeof name, AGENT_PIPE_NAME_FMT, (unsigned long)pid);
    if (n < 0 || (size_t)n >= sizeof name) return 0;
    if (WaitNamedPipeA(name, 0)) return 1;
    return GetLastError() == ERROR_SEM_TIMEOUT ? 1 : 0;
}

/* 注入 + 启动。两者成败必须分开报：注入成功只是 dll 躺在目标进程里，入口返回 TC_START_OK 才叫就绪。 */
static int deploy_agent(DWORD pid, const agent_deploy* req) {
    char cfg_path[MAX_PATH];
    cfg_path[0] = '\0';

    /* 先查再碰目标进程：已有设施就一个字节都不写进去。 */
    if (facility_present(pid)) {
        fprintf(stderr,
                "目标进程 pid=%lu 里已经有 agent 在跑（管道 " AGENT_PIPE_NAME_FMT
                " 已存在）：一个进程只允许一个设施，本次不注入。\n",
                (unsigned long)pid, (unsigned long)pid);
        return TC_EXIT_USAGE;
    }

    if (!req->inject_only) {
        /* 先备好面包屑路径再碰目标进程：参数不对就失败在注入之前，别留下「注入了、起不来」。 */
        if (!prepare_cfg_path(req->cfg_option, pid, cfg_path, sizeof cfg_path))
            return TC_EXIT_FAILED;
    }

    int rc = inject_dll(pid, req);
    if (rc != TC_EXIT_OK) return rc;
    if (req->inject_only) return TC_EXIT_OK;

    /* 到这里 dll 已经在目标进程里：下面任何一种失败都是「已注入但未启动」，单独一个退出码，
       免得调用方把「注入了」读成「设施就绪」。 */
    uintptr_t module_base = 0;
    uintptr_t offset = 0;
    if (!find_module_base(pid, req->dll_ansi, &module_base) ||
        !resolve_entry_offset(req->dll_wide, &offset) ||
        !start_facility(pid, module_base + offset, module_base, cfg_path)) {
        fprintf(stderr, "已注入但未启动 pid=%lu dll=%s cfg=%s\n", (unsigned long)pid,
                req->dll_ansi, cfg_path);
        return TC_EXIT_INJECTED_NOT_STARTED;
    }
    return TC_EXIT_OK;
}

/* 启动路径：CREATE_SUSPENDED 保证注入与调入口期间主线程还没跑第一行，成功了才放行。 */
static int launch_and_inject(const char* exe_path, const agent_deploy* req) {
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    ZeroMemory(&pi, sizeof pi);

    /* 工作目录必须是 exe 所在目录。传 NULL 会让子进程继承 loader 的 cwd，游戏随后在自己的
       init 里断言 `campaign.levels.len != 0` 直接退（实测崩在 initialize.nim:219）。 */
    char exe_dir[MAX_PATH];
    snprintf(exe_dir, sizeof exe_dir, "%s", exe_path);
    char* dir_sep = strrchr(exe_dir, '\\');
    if (dir_sep != NULL) {
        *dir_sep = '\0';
    } else {
        exe_dir[0] = '\0';
    }

    if (!CreateProcessA(exe_path, NULL, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL,
                        exe_dir[0] != '\0' ? exe_dir : NULL, &si,
                        &pi)) {
        print_win32_error("CreateProcessA", GetLastError());
        return TC_EXIT_FAILED;
    }

    int rc = deploy_agent(pi.dwProcessId, req);
    if (rc == TC_EXIT_OK && ResumeThread(pi.hThread) == (DWORD)-1) {
        print_win32_error("ResumeThread", GetLastError());
        rc = TC_EXIT_FAILED;
    }
    if (rc != TC_EXIT_OK) {
        /* 没起来就不能放行：注入失败、设施没起来、ResumeThread 失败都属于「游戏启动着但
           没有 agent」，比明确失败更难查。主线程还挂着，TerminateProcess 收得干净。 */
        TerminateProcess(pi.hProcess, 1);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return rc;
}

/* attach 路径。spec §5.1 要求 attach 时全线程暂停再注入与调入口 —— 任一步失败也**一定**
   恢复（否则游戏被我们冻在那儿，是最糟的失败形态）。所以恢复只有一个出口：`done:`。
   新增退出路径时不要再写恢复循环 —— 把 rc 置好 `goto done` 就够，漏不掉。 */
static int attach_and_inject(DWORD pid, const agent_deploy* req) {
    int rc = TC_EXIT_FAILED;

    /* 句柄要留到恢复时用，所以不能边遍历边关。
       prior[i] 是 SuspendThread 返回的**调用前**挂起计数：它只说明这条线程事先挂着几次（诊断用），
       不决定恢复次数 —— 我们只往上加了一次，撤销也就是一次。按 prior 值恢复会把游戏自己挂起的
       线程放跑，而且 prior==0 的那批一次都不会恢复（整进程冻住的种子就是这么来的）。 */
    HANDLE suspended[TC_MAX_TARGET_THREADS];
    DWORD prior[TC_MAX_TARGET_THREADS];
    size_t suspended_count = 0;
    size_t preexisting = 0;
    size_t resume_failed = 0;
    DWORD resume_error = 0;
    int too_many = 0;

    /* 上面这些必须在第一个 goto 之前初始化完：C 允许跳过初始化跳过去，done: 的循环会读到垃圾。 */
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        print_win32_error("CreateToolhelp32Snapshot", GetLastError());
        goto done; /* 还没挂起任何线程，done: 的循环自然空转 */
    }

    THREADENTRY32 entry;
    ZeroMemory(&entry, sizeof entry);
    entry.dwSize = sizeof entry;
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != pid) continue;
            if (suspended_count >= TC_MAX_TARGET_THREADS) {
                too_many = 1;
                break;
            }
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
            /* 打不开的线程（刚好在退出）跳过：它没在跑业务代码，也就无从暂停。 */
            if (thread == NULL) continue;
            DWORD previous = SuspendThread(thread);
            if (previous == (DWORD)-1) {
                /* 已经挂起的线程再挂一次照样成功，所以这里失败通常就是线程已经没了。 */
                CloseHandle(thread);
                continue;
            }
            suspended[suspended_count] = thread;
            prior[suspended_count] = previous;
            ++suspended_count;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);

    if (too_many) {
        /* 不静默只暂停一部分（那等于没暂停）；已挂起的由 done: 恢复。 */
        fprintf(stderr, "目标进程线程数超过 %d，v1 不做部分暂停（等于没暂停）。\n",
                TC_MAX_TARGET_THREADS);
        goto done;
    }

    rc = deploy_agent(pid, req);

done:
    for (size_t i = 0; i < suspended_count; ++i) {
        if (prior[i] != 0) ++preexisting;
        if (ResumeThread(suspended[i]) == (DWORD)-1) {
            ++resume_failed;
            resume_error = GetLastError();
        }
        CloseHandle(suspended[i]);
    }
    if (suspended_count > 0) {
        printf("已恢复线程 %zu 条（其中 %zu 条在暂停前就已挂起）\n", suspended_count,
               preexisting);
    }
    if (resume_failed > 0) {
        /* 没恢复完等于没恢复：退 0 会让调用方以为目标进程好好的。 */
        fprintf(stderr,
                "恢复线程失败 %zu/%zu 条（最后一次 Win32 错误 %lu）：目标进程里还有线程挂着，"
                "需要重启游戏\n",
                resume_failed, suspended_count, (unsigned long)resume_error);
        rc = TC_EXIT_FAILED;
    }
    return rc;
}

/* 按进程名自动找游戏：`--dll` 单独可用就是为了省掉记 PID 这一步。
   找到多个同名进程时**不替你挑** —— 往一个无关进程里塞 hook 比直接失败难查得多。 */
typedef struct {
    DWORD pid;
    char exe[MAX_PATH];
} tc_process_match;

/* 进程名不区分大小写地找子串：snapshot 给的是原始 exe 文件名，不保证大小写与常量一致。
   逐字符比而不用 strstr：`<ctype.h>` 的实参必须转 unsigned char，而 strstr 没有大小写无关版。 */
static int process_name_has(const char* name, const char* needle) {
    size_t n = strlen(needle);
    if (n == 0) return 1;
    for (const char* p = name; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < n && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            ++i;
        if (i == n) return 1;
    }
    return 0;
}

/* 收集 exe 名里含 needle 的进程。`*count` 是**真实**命中数：装不下的只计数不存，
   这样「进程太多分不清」也能明说，而不是悄悄只看前几个。 */
static int collect_process_matches(const char* needle, tc_process_match* out, size_t cap,
                                   size_t* count) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        print_win32_error("CreateToolhelp32Snapshot(进程)", GetLastError());
        return 0;
    }

    *count = 0;
    PROCESSENTRY32 entry;
    ZeroMemory(&entry, sizeof entry);
    entry.dwSize = sizeof entry;
    if (Process32First(snapshot, &entry)) {
        do {
            if (!process_name_has(entry.szExeFile, needle)) continue;
            if (*count < cap) {
                out[*count].pid = entry.th32ProcessID;
                snprintf(out[*count].exe, sizeof out[*count].exe, "%s", entry.szExeFile);
            }
            *count += 1;
        } while (Process32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return 1;
}

/* 缺省路径：找正在运行的「Turing Complete.exe」。找不到就把候选列出来 —— 名字不同（Steam 之外的
   分发包）或者游戏根本没跑，两种情况的下一步不一样，得让调用方看见再决定。 */
static int pick_running_game(DWORD* out_pid) {
    tc_process_match matches[TC_MAX_PROCESS_MATCHES];
    size_t count = 0;
    if (!collect_process_matches(TC_GAME_EXE_NAME, matches, TC_MAX_PROCESS_MATCHES, &count))
        return 0;

    if (count == 1) {
        *out_pid = matches[0].pid;
        printf("自动找到 " TC_GAME_EXE_NAME "：pid=%lu\n", (unsigned long)matches[0].pid);
        return 1;
    }

    if (count > 1) {
        fprintf(stderr, "有 %zu 个进程叫 " TC_GAME_EXE_NAME "，不替你挑（用 --pid 指定）：\n",
                count);
        size_t shown = count < TC_MAX_PROCESS_MATCHES ? count : TC_MAX_PROCESS_MATCHES;
        for (size_t i = 0; i < shown; ++i)
            fprintf(stderr, "  pid=%lu %s\n", (unsigned long)matches[i].pid, matches[i].exe);
        return 0;
    }

    fprintf(stderr, "没找到正在运行的 " TC_GAME_EXE_NAME "。\n");
    tc_process_match candidates[TC_MAX_PROCESS_MATCHES];
    size_t candidate_count = 0;
    if (!collect_process_matches("Turing", candidates, TC_MAX_PROCESS_MATCHES, &candidate_count) ||
        candidate_count == 0) {
        fprintf(stderr, "名字里带 Turing 的进程也没有：游戏没在跑就用 --exe 启动它。\n");
        return 0;
    }
    fprintf(stderr, "名字里带 Turing 的进程：\n");
    size_t shown = candidate_count < TC_MAX_PROCESS_MATCHES ? candidate_count
                                                         : TC_MAX_PROCESS_MATCHES;
    for (size_t i = 0; i < shown; ++i)
        fprintf(stderr, "  pid=%lu %s\n", (unsigned long)candidates[i].pid, candidates[i].exe);
    fprintf(stderr, "是游戏就用 --pid 指定它。\n");
    return 0;
}

int main(int argc, char** argv) {
    const char* exe_path = NULL;
    const char* pid_text = NULL;
    const char* dll_path = NULL;
    const char* cfg_option = NULL;
    int inject_only = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            return TC_EXIT_OK;
        } else if (strcmp(argv[i], "--exe") == 0) {
            if (!take_option(argc, argv, &i, &exe_path)) return TC_EXIT_USAGE;
        } else if (strcmp(argv[i], "--pid") == 0) {
            if (!take_option(argc, argv, &i, &pid_text)) return TC_EXIT_USAGE;
        } else if (strcmp(argv[i], "--dll") == 0) {
            if (!take_option(argc, argv, &i, &dll_path)) return TC_EXIT_USAGE;
        } else if (strcmp(argv[i], "--cfg") == 0) {
            if (!take_option(argc, argv, &i, &cfg_option)) return TC_EXIT_USAGE;
        } else if (strcmp(argv[i], "--inject-only") == 0) {
            inject_only = 1;
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            print_usage(stderr);
            return TC_EXIT_USAGE;
        }
    }

    if (dll_path == NULL) return usage_error("必须给 --dll <产品 dll>");
    /* 都不给 = 自动找：`--dll` 单独可用就是为这一步；给了哪个就按哪个走。 */
    if (exe_path != NULL && pid_text != NULL)
        return usage_error("--exe 与 --pid 只能给一个（都不给 = 自动找正在运行的游戏）");
    /* 不过「给了但不用」：--cfg 只在调入口时有意义。 */
    if (inject_only && cfg_option != NULL)
        return usage_error("--inject-only 不调 " AGENT_START_NAME "，不能同时给 --cfg");

    /* dll 路径先解析：路径不对就在动目标进程之前失败，别先把游戏启动起来。 */
    char dll_ansi[MAX_PATH];
    wchar_t dll_wide[MAX_PATH];
    if (!resolve_dll_path(dll_path, dll_ansi, dll_wide)) return TC_EXIT_FAILED;
    agent_deploy req = {dll_ansi, dll_wide, cfg_option, inject_only};

    if (exe_path != NULL) return launch_and_inject(exe_path, &req);

    DWORD pid = 0;
    if (pid_text != NULL) {
        if (!parse_pid(pid_text, &pid)) {
            fprintf(stderr, "--pid 要给正整数，收到的是「%s」\n", pid_text);
            return TC_EXIT_USAGE;
        }
    } else if (!pick_running_game(&pid)) {
        return TC_EXIT_FAILED;
    }
    return attach_and_inject(pid, &req);
}
