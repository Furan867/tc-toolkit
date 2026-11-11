/* tc_loader：把 agent DLL 注入目标游戏，再调用它的初始化出口 agent_start。
 *
 * 为什么只有这里能写别人的进程：写目标进程内存 / 改线程上下文只允许出现在 `native/loader/`
 * （spec §5.1）；`libs/winmem.py` 保持只读，`native/forward/` 不认识进程外的世界。
 *
 * 两条路（spec §5.1）：
 *   --exe  ：CreateProcess(CREATE_SUSPENDED) → 注入 → agent_start → ResumeThread（游戏还没跑起来，
 *            注入期间主线程挂着，天然满足「全线程暂停」）。
 *   --pid  ：先暂停目标进程的全部线程 → 注入 → agent_start → 恢复。
 *
 * 注入手段是 CreateRemoteThread(LoadLibraryW)：一段路径写进目标进程，让目标自己的加载器去加载。
 * 初始化是第二个远程线程，起调地址 = 目标进程里该 dll 的**模块基址** + 本进程量出来的 **RVA**。
 * 基址从目标进程的模块表里查，不能拿远程线程退出码当基址（那是 LoadLibraryW 返回值截成 32 位，
 * 64 位进程装不下）；RVA 由「本进程 LoadLibrary + GetProcAddress 后减去本地基址」得到。
 * 两样都不硬编码偏移 —— 硬编码会在每次重编 / 游戏更新后静默调到别的地方。
 *
 * 「注入成功」与「agent 起来了」是两件事，退出码分开报（见 TC_EXIT_*）：前者只说 dll 在目标进程里，
 * 后者才说初始化契约兑现了（spec §9 不静默降级）。
 */
#include <windows.h>
#include <tlhelp32.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* 只为常量（导出名、返回码）与签名：loader 不链 agent，函数是按名字 GetProcAddress 找的。
   相对路径是因为 native/CMakeLists.txt 没给 tc_loader 加 agent/ 的 include 目录。 */
#include "../agent/agent.h"

#define TC_EXIT_OK 0
#define TC_EXIT_FAILED 1
#define TC_EXIT_USAGE 2
/* 注入成功但 agent_start 没起来：与「注入失败」分开，否则调用方会把两者读成同一件事。 */
#define TC_EXIT_INJECTED_NOT_STARTED 3

/* 设施唯一的进程级标记（设施启动时建），格式串与 facility.c 的 TC_FACILITY_MUTEX_NAME_FMT
 * 逐字一致：那里是唯一创建它的人，这里是唯一读它的人。pid 是**目标进程**的，不是 loader 自己的。 */
#define TC_FACILITY_MUTEX_NAME_FMT "Local\\tc_facility_%lu"

/* 暂停窗口里最多接住这么多线程：Turing Complete 是十几个，256 是给「参数给错、指到别的进程」
   留的余量 —— 接不住就明说失败，不静默只暂停一部分（那等于没暂停）。 */
#define TC_MAX_TARGET_THREADS 256

/* 一次「注入 + 启动」请求：--exe 与 --pid 只差进程是怎么来的，剩下走同一条。 */
typedef struct {
    const char* dll_ansi;    /* 注入用的绝对路径（ANSI：打印与模块表比对用） */
    const wchar_t* dll_wide; /* 同一个路径的 UTF-16：注入的 LoadLibraryW 与本地量 RVA 都吃它 */
    const char* cfg_option;  /* --cfg 原始值；NULL = 用 tmp/agent/<pid>_<starttime>/ 缺省 */
    const char* profile_option; /* --profile 原始值；NULL = 不给画像，agent 自己报 profile_error */
    int inject_only;         /* 非 0 = 只注入，不调 agent_start */
} agent_deploy;

static void print_usage(FILE* out) {
    fputs("用法：\n"
          "  tc_loader --exe <游戏 exe> --dll <agent dll> [--cfg <路径>] [--profile <画像 JSON>]\n"
          "            [--inject-only]\n"
          "      以 CREATE_SUSPENDED 启动 exe，注入 dll，调 agent_start，再 ResumeThread。\n"
          "  tc_loader --pid <PID> --dll <agent dll> [--cfg <路径>] [--profile <画像 JSON>]\n"
          "            [--inject-only]\n"
          "      注入已运行的进程：先暂停它的全部线程，注入，调 agent_start，再恢复。\n"
          "  tc_loader --help\n"
          "\n"
          "  --cfg <路径>   agent_start 的面包屑文件（不会自动建文件，只建父目录）。\n"
          "                 缺省：<当前目录>\\tmp\\agent\\<pid>_<starttime>\\agent_start.txt，\n"
          "                 starttime 是目标进程的启动时间（与 libs/paths.agent_dir 同一含义）。\n"
          "                 路径一律转成绝对路径再写进目标进程：它的当前目录与本进程不同。\n"
          "  --profile <画像 JSON>\n"
          "                 目标函数表（tools/agent_profile.py 生成的 compat/agent_profiles/<id>.json）。\n"
          "                 转成绝对路径后写进 <cfg 目录>\\" AGENT_PROFILE_MARKER_NAME "，agent_start 只从那里读；\n"
          "                 读不到或解析不了就一个 hook 都不装（status 报 profile_error）。\n"
          "                 不给 = 不写，agent 自己报 profile_error。\n"
          "  --inject-only  只注入 dll，不调 agent_start（排查「加载得进、起不来」时用）。\n"
          "\n"
          "退出码：0 成功；1 注入失败（含 cfg / 画像路径建不出来，打印 Win32 错误）；\n"
          "        2 参数或环境错误（含目标进程里已有设施在跑，见上）；\n"
          "        3 已注入但 agent_start 未启动（地址解析失败或 agent 返回非 0）—— 这不等同于没注入。\n",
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
   父目录在这里建好 —— agent 只管写文件，不自己猜 tmp/（spec §5.3）。 */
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

    /* kernel32 里一定有 LoadLibraryW；它的原型与 LPTHREAD_START_ROUTINE 只差返回类型，
       这是「让目标进程自己加载 dll」的标准做法。 */
    FARPROC load_library =
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
    if (load_library == NULL) {
        print_win32_error("GetProcAddress(LoadLibraryW)", GetLastError());
        goto done;
    }

    HANDLE thread = CreateRemoteThread(process, NULL, 0, (LPTHREAD_START_ROUTINE)load_library,
                                       remote_path, 0, NULL);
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

/* 返回码定义在 agent.h（单一来源）；这里只把数值翻成一句人话，不另立一套码。 */
static const char* agent_result_text(DWORD code) {
    switch (code) {
    case AGENT_OK: return "成功";
    case AGENT_ERR_NO_CONFIG: return "cfg 是 NULL 或空串";
    case AGENT_ERR_NOT_LOADED: return "DllMain 没跑过（不是 loader 加载进来的）";
    case AGENT_ERR_ALREADY_STARTED: return "这次加载里已经启动过";
    case AGENT_ERR_BREADCRUMB: return "面包屑写不出来（看目标进程的权限）";
    case AGENT_ERR_IPC: return "本地管道端点起不来";
    default: return "未知返回码";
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

/* agent_start 的 RVA 只能在本进程里量：把同一个 dll 加载进来，按导出名取地址，再减去本地模块基址。
   远端地址 = 远端模块基址 + 这个 RVA，不硬编码偏移 —— 硬编码会在每次重编 / 游戏更新后静默
   调到别的地方（spec §5.1 「不猜地址」）。 */
static int resolve_agent_start_offset(const wchar_t* dll_wide, uintptr_t* out_offset) {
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

/* 在 cfg 同目录写一个小文件（`agent.pipe` / `agent.profile`）：两者的位置约定相同 —— 目录由
   loader 决定并写进 cfg，agent 只按 cfg 的目录去找，不去猜 tmp/（spec §5.3）。
   不写换行：Python 侧会 strip，agent 自己会去首尾空白。 */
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

/* 画像的**绝对路径**写进 cfg 同目录的 `agent.profile`；agent_start 只从这里读画像（spec §9：
   画像经 AgentConfig 传进去，不由 agent 自己找）。相对路径必须在写之前定死 —— 目标进程的
   当前目录与本进程不同，写到文件里一个相对路径，agent 会去它那边解析成别的东西。 */
static int write_profile_marker(const char* cfg_path, const char* profile_option) {
    char absolute[MAX_PATH];
    DWORD n = GetFullPathNameA(profile_option, MAX_PATH, absolute, NULL);
    if (n == 0 || n >= MAX_PATH) {
        print_win32_error("GetFullPathNameA(--profile)", GetLastError());
        return 0;
    }
    if (GetFileAttributesA(absolute) == INVALID_FILE_ATTRIBUTES) {
        print_win32_error("GetFileAttributesA(--profile)", GetLastError());
        return 0;
    }
    if (!write_file_beside_cfg(cfg_path, AGENT_PROFILE_MARKER_NAME, absolute)) return 0;
    printf("画像已写 %s -> %s\n", AGENT_PROFILE_MARKER_NAME, absolute);
    return 1;
}

/* 在目标进程里开一个线程调 agent_start(remote_cfg)：远程线程的退出码就是它返回的 int 截成 32 位。
   远端 cfg 内存在线程结束后释放 —— 调用期间它必须有效，之后 agent 不再持有它。 */
static int start_agent(DWORD pid, uintptr_t remote_start, uintptr_t module_base,
                       const char* cfg_path) {
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE,
                                FALSE, pid);
    if (process == NULL) {
        print_win32_error("OpenProcess(agent_start)", GetLastError());
        return 0;
    }

    int started = 0;
    SIZE_T size = strlen(cfg_path) + 1;
    LPVOID remote_cfg = VirtualAllocEx(process, NULL, size, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
    if (remote_cfg == NULL) {
        print_win32_error("VirtualAllocEx(cfg)", GetLastError());
        goto done;
    }
    if (!WriteProcessMemory(process, remote_cfg, cfg_path, size, NULL)) {
        print_win32_error("WriteProcessMemory(cfg)", GetLastError());
        goto done;
    }

    printf("agent_start 远端地址 0x%llx（模块基址 0x%llx + RVA 0x%llx）\n",
           (unsigned long long)remote_start, (unsigned long long)module_base,
           (unsigned long long)(remote_start - module_base));

    HANDLE thread = CreateRemoteThread(process, NULL, 0, (LPTHREAD_START_ROUTINE)remote_start,
                                       remote_cfg, 0, NULL);
    if (thread == NULL) {
        print_win32_error("CreateRemoteThread(agent_start)", GetLastError());
        goto done;
    }
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) {
        print_win32_error("WaitForSingleObject(agent_start)", GetLastError());
        CloseHandle(thread);
        goto done;
    }
    DWORD exit_code = 0;
    if (!GetExitCodeThread(thread, &exit_code)) {
        print_win32_error("GetExitCodeThread(agent_start)", GetLastError());
        CloseHandle(thread);
        goto done;
    }
    CloseHandle(thread);

    if (exit_code != AGENT_OK) {
        fprintf(stderr, "agent_start 返回 %lu（%s）：pid=%lu cfg=%s\n", (unsigned long)exit_code,
                agent_result_text(exit_code), (unsigned long)pid, cfg_path);
        goto done;
    }

    if (!write_pipe_discovery(cfg_path, pid)) goto done;
    printf("已启动 agent pid=%lu cfg=%s\n", (unsigned long)pid, cfg_path);
    started = 1;

done:
    if (remote_cfg != NULL) VirtualFreeEx(process, remote_cfg, 0, MEM_RELEASE);
    CloseHandle(process);
    return started;
}

/* 目标进程里已经有设施在跑就不注入第二个：两个设施把帧泵叠成两份（tick 从 1800 次/秒涨到几十万
   次/秒，UI 不再响应，docs/pitfalls.md）。判据是设施启动时建的命名互斥量 —— 能打开就说明有实例
   活着。名字构造失败 / 打不开一律放行：拒绝注入只能因为「确实有一个在跑」，查不出来不是证据。
   输出 name 只在返回 1 时有效（给错误消息看具体是哪个对象）。 */
static int facility_instance_present(DWORD pid, char* name, size_t cap) {
    int n = snprintf(name, cap, TC_FACILITY_MUTEX_NAME_FMT, (unsigned long)pid);
    if (n <= 0 || (size_t)n >= cap) {
        name[0] = '\0';
        return 0;
    }
    HANDLE mutex = OpenMutexA(SYNCHRONIZE, FALSE, name);
    if (mutex == NULL) {
        name[0] = '\0'; /* ERROR_FILE_NOT_FOUND = 没有设施；其余错误也当查不出来 */
        return 0;
    }
    CloseHandle(mutex);
    return 1;
}

/* 注入 + 启动。两者成败必须分开报：注入成功只是 dll 躺在目标进程里，agent_start 返回 0 才叫就绪。 */
static int deploy_agent(DWORD pid, const agent_deploy* req) {
    char mutex_name[64];
    if (facility_instance_present(pid, mutex_name, sizeof mutex_name)) {
        fprintf(stderr,
                "拒绝注入：pid=%lu 里已经有设施在跑（互斥量 %s 存在）。\n"
                "  同一进程里注入第二个设施会让帧泵叠成两份：tick 从 1800 次/秒涨到几十万次/秒，\n"
                "  UI 不再响应（docs/pitfalls.md）。要重新注入先退出那个游戏进程。\n",
                (unsigned long)pid, mutex_name);
        return TC_EXIT_USAGE;
    }

    char cfg_path[MAX_PATH];
    cfg_path[0] = '\0';

    if (!req->inject_only) {
        /* 先备好面包屑路径再碰目标进程：参数不对就失败在注入之前，别留下「注入了、起不来」。 */
        if (!prepare_cfg_path(req->cfg_option, pid, cfg_path, sizeof cfg_path))
            return TC_EXIT_FAILED;
        /* 画像得在 agent_start 之前落盘（agent 在初始化里读它）。写不出来就失败在注入前：
           给了画像就是要它生效，注入一个「看上去带了画像」的 agent 比明确失败难查得多。 */
        if (req->profile_option != NULL &&
            !write_profile_marker(cfg_path, req->profile_option))
            return TC_EXIT_FAILED;
    }

    int rc = inject_dll(pid, req);
    if (rc != TC_EXIT_OK) return rc;
    if (req->inject_only) return TC_EXIT_OK;

    /* 到这里 dll 已经在目标进程里：下面任何一种失败都是「已注入但未启动」，单独一个退出码，
       免得调用方把「注入了」读成「agent 就绪」。 */
    uintptr_t module_base = 0;
    uintptr_t offset = 0;
    if (!find_module_base(pid, req->dll_ansi, &module_base) ||
        !resolve_agent_start_offset(req->dll_wide, &offset) ||
        !start_agent(pid, module_base + offset, module_base, cfg_path)) {
        fprintf(stderr, "已注入但未启动 pid=%lu dll=%s cfg=%s\n", (unsigned long)pid,
                req->dll_ansi, cfg_path);
        return TC_EXIT_INJECTED_NOT_STARTED;
    }
    return TC_EXIT_OK;
}

/* 启动路径：CREATE_SUSPENDED 保证注入与 agent_start 期间主线程还没跑第一行，成功了才放行。 */
static int launch_and_inject(const char* exe_path, const agent_deploy* req) {
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    ZeroMemory(&pi, sizeof pi);

    if (!CreateProcessA(exe_path, NULL, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si,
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
        /* 没起来就不能放行：注入失败、agent_start 失败、ResumeThread 失败都属于「游戏启动着但
           没有 agent」，比明确失败更难查。主线程还挂着，TerminateProcess 收得干净。 */
        TerminateProcess(pi.hProcess, 1);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return rc;
}

/* attach 路径。spec §5.1 要求 attach 时全线程暂停再注入与 agent_start —— 任一步失败也**一定**
   恢复（否则游戏被我们冻在那儿，是最糟的失败形态）。 */
static int attach_and_inject(DWORD pid, const agent_deploy* req) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        print_win32_error("CreateToolhelp32Snapshot", GetLastError());
        return TC_EXIT_FAILED;
    }

    /* 句柄要留到恢复时用，所以不能边遍历边关。 */
    HANDLE suspended[TC_MAX_TARGET_THREADS];
    size_t suspended_count = 0;
    int too_many = 0;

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
            if (SuspendThread(thread) == (DWORD)-1) {
                /* 已经挂起的线程再挂一次照样成功，所以这里失败通常就是线程已经没了。 */
                CloseHandle(thread);
                continue;
            }
            suspended[suspended_count++] = thread;
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);

    if (too_many) {
        fprintf(stderr, "目标进程线程数超过 %d，v1 不做部分暂停（等于没暂停）。\n",
                TC_MAX_TARGET_THREADS);
        for (size_t i = 0; i < suspended_count; ++i) {
            ResumeThread(suspended[i]);
            CloseHandle(suspended[i]);
        }
        return TC_EXIT_FAILED;
    }

    int rc = deploy_agent(pid, req);

    for (size_t i = 0; i < suspended_count; ++i) {
        ResumeThread(suspended[i]);
        CloseHandle(suspended[i]);
    }
    return rc;
}

int main(int argc, char** argv) {
    const char* exe_path = NULL;
    const char* pid_text = NULL;
    const char* dll_path = NULL;
    const char* cfg_option = NULL;
    const char* profile_option = NULL;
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
        } else if (strcmp(argv[i], "--profile") == 0) {
            if (!take_option(argc, argv, &i, &profile_option)) return TC_EXIT_USAGE;
        } else if (strcmp(argv[i], "--inject-only") == 0) {
            inject_only = 1;
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            print_usage(stderr);
            return TC_EXIT_USAGE;
        }
    }

    if (dll_path == NULL) return usage_error("必须给 --dll <agent dll>");
    if ((exe_path == NULL) == (pid_text == NULL))
        return usage_error("--exe 与 --pid 必须且只能给一个");
    /* 不过「给了但不用」：--cfg / --profile 只在调 agent_start 时有意义。 */
    if (inject_only && cfg_option != NULL)
        return usage_error("--inject-only 不调 agent_start，不能同时给 --cfg");
    if (inject_only && profile_option != NULL)
        return usage_error("--inject-only 不调 agent_start，不能同时给 --profile");

    /* dll 路径先解析：路径不对就在动目标进程之前失败，别先把游戏启动起来。 */
    char dll_ansi[MAX_PATH];
    wchar_t dll_wide[MAX_PATH];
    if (!resolve_dll_path(dll_path, dll_ansi, dll_wide)) return TC_EXIT_FAILED;
    agent_deploy req = {dll_ansi, dll_wide, cfg_option, profile_option, inject_only};

    if (exe_path != NULL) return launch_and_inject(exe_path, &req);

    DWORD pid = 0;
    if (!parse_pid(pid_text, &pid)) {
        fprintf(stderr, "--pid 要给正整数，收到的是「%s」\n", pid_text);
        return TC_EXIT_USAGE;
    }
    return attach_and_inject(pid, &req);
}
