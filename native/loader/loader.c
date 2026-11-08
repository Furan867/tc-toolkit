/* tc_loader：把 agent DLL 注入目标游戏的 host exe。
 *
 * 为什么只有这里能写别人的进程：写目标进程内存 / 改线程上下文只允许出现在 `native/loader/`
 * （spec §5.1）；`libs/winmem.py` 保持只读，`native/forward/` 不认识进程外的世界。
 *
 * 两条路（spec §5.1）：
 *   --exe  ：CreateProcess(CREATE_SUSPENDED) → 注入 → ResumeThread（游戏还没跑起来，注入期间
 *            主线程挂着，天然满足「全线程暂停」）。
 *   --pid  ：先暂停目标进程的全部线程 → 注入 → 恢复。v1 只做注入；暂停/恢复的顺序先按 spec 摆好，
 *            将来 agent_start 与首批 hook 就插在「注入」与「恢复」之间。
 *
 * 注入手段是 CreateRemoteThread(LoadLibraryW)：一段路径写进目标进程，让目标自己的加载器去加载。
 *
 * v1 不调用 agent_start：远端 `agent_start` 要先在目标进程里按 PE 导出表解析出函数地址，
 * 硬编码偏移会在每次游戏更新后静默调错地方。所以本工具只负责把 dll 加载进去 —— 加载成功不等于
 * 启动成功，谁调 agent_start 由后续步骤决定（这一句是为了不让输出把「注入成功」说成「agent 已就绪」）。
 */
#include <windows.h>
#include <tlhelp32.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define TC_EXIT_OK 0
#define TC_EXIT_FAILED 1
#define TC_EXIT_USAGE 2

/* 暂停窗口里最多接住这么多线程：Turing Complete 是十几个，256 是给「参数给错、指到别的进程」
   留的余量 —— 接不住就明说失败，不静默只暂停一部分（那等于没暂停）。 */
#define TC_MAX_TARGET_THREADS 256

static void print_usage(FILE* out) {
    fputs("用法：\n"
          "  tc_loader --exe <游戏 exe> --dll <agent dll>\n"
          "      以 CREATE_SUSPENDED 启动 exe，注入 dll，再 ResumeThread。\n"
          "  tc_loader --pid <PID> --dll <agent dll>\n"
          "      注入已运行的进程：先暂停它的全部线程，注入，再恢复。\n"
          "  tc_loader --help\n"
          "\n"
          "退出码：0 成功；1 注入失败（打印 Win32 错误）；2 参数错误。\n"
          "只做注入，不调用 agent_start：加载成功不等于 agent 已启动。\n",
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

/* 注入 = 在目标进程里分配一段内存放 dll 路径，再开一个远程线程执行 LoadLibraryW(那段路径)。
   调用方负责「目标进程此刻没有别的线程正在跑业务代码」（启动路径靠 CREATE_SUSPENDED，
   attach 路径靠暂停全部线程）。成功返回 TC_EXIT_OK。 */
static int inject_dll(DWORD pid, const char* dll_path) {
    char abs_ansi[MAX_PATH];
    wchar_t abs_wide[MAX_PATH];
    if (!resolve_dll_path(dll_path, abs_ansi, abs_wide)) return TC_EXIT_FAILED;

    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                     PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                                 FALSE, pid);
    if (process == NULL) {
        print_win32_error("OpenProcess", GetLastError());
        return TC_EXIT_FAILED;
    }

    int rc = TC_EXIT_FAILED;
    SIZE_T size = (wcslen(abs_wide) + 1) * sizeof(wchar_t);
    LPVOID remote_path = VirtualAllocEx(process, NULL, size, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
    if (remote_path == NULL) {
        print_win32_error("VirtualAllocEx", GetLastError());
        goto done;
    }

    if (!WriteProcessMemory(process, remote_path, abs_wide, size, NULL)) {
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
                (unsigned long)pid, abs_ansi);
        goto done;
    }

    printf("已注入 pid=%lu dll=%s\n", (unsigned long)pid, abs_ansi);
    rc = TC_EXIT_OK;

done:
    if (remote_path != NULL) VirtualFreeEx(process, remote_path, 0, MEM_RELEASE);
    CloseHandle(process);
    return rc;
}

/* 启动路径：CREATE_SUSPENDED 保证注入时主线程还没跑第一行，注入完成后才放行。 */
static int launch_and_inject(const char* exe_path, const char* dll_path) {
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

    int rc = inject_dll(pi.dwProcessId, dll_path);
    if (rc == TC_EXIT_OK) {
        if (ResumeThread(pi.hThread) == (DWORD)-1) {
            print_win32_error("ResumeThread", GetLastError());
            rc = TC_EXIT_FAILED;
        }
    } else {
        /* 注入失败就不能把它 ResumeThread 放出去：那是「游戏启动了但没有 agent」，比明确失败更难查。
           主线程还挂着，TerminateProcess 收得干净。 */
        TerminateProcess(pi.hProcess, 1);
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return rc;
}

/* attach 路径。spec §5.1 要求 attach 时全线程暂停再注入 —— 这里先按这个顺序摆好，
   注入失败也**一定**恢复（否则游戏被我们冻在那儿，是最糟的失败形态）。 */
static int attach_and_inject(DWORD pid, const char* dll_path) {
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

    int rc = inject_dll(pid, dll_path);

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
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            print_usage(stderr);
            return TC_EXIT_USAGE;
        }
    }

    if (dll_path == NULL) return usage_error("必须给 --dll <agent dll>");
    if ((exe_path == NULL) == (pid_text == NULL))
        return usage_error("--exe 与 --pid 必须且只能给一个");

    if (exe_path != NULL) return launch_and_inject(exe_path, dll_path);

    DWORD pid = 0;
    if (!parse_pid(pid_text, &pid)) {
        fprintf(stderr, "--pid 要给正整数，收到的是「%s」\n", pid_text);
        return TC_EXIT_USAGE;
    }
    return attach_and_inject(pid, dll_path);
}
