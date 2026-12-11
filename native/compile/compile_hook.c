/* compile_hook.c —— 转发 compile.dll 的三个导出，顺手记录 compile() 的输入与产物。
 *
 * 为什么用这个办法
 * ----------------
 * 游戏 exe 是用 Nim 的 dynlib **按名字**取编译器的（符号 loadLib__pureZdynlib_u3 /
 * symAddr__pureZdynlib_u74 = LoadLibrary + GetProcAddress）。既然是按名字取，
 * 那只要让 "compile.dll" 这个名字指向我们就够了 —— 真正的实现改名成
 * compile_real.dll，我们只做转发。
 *
 * 分两层
 * ------
 *   `native/forward/`  —— **机制**：路径表注入 / 原实现符号 / 调用编号 / 捕获落盘 / 日志 /
 *                        指纹 / 配置读取 / 加载时清理。它不认识「转发了谁」，将来转发别的 dll
 *                        复用同一份（`docs/specs/2026-11-05-toolkit-architecture.md` §5.2）。
 *   本文件（壳）     —— **业务**：compile 服务、后端选择、处理器注册表、导出与 DllMain。
 *   `native/backend/` —— **实现**：`compiler_backend`（`backend.h`）的两份 —— `simplexc.c`
 *                       （进程内调我们的 C++ 编译器核心）与 ref（转交原实现）。
 *
 * 比起之前"调试器 + 硬件断点"的做法：
 *   · 不占用 CPU 的 DR0-DR3（那是**全局**资源，游戏或 Steam overlay 可能自己也在用
 *     —— 实测因此崩了两次游戏）
 *   · 不拖慢游戏（调试器附加会让每个异常、每次线程创建都绕一趟调试器）
 *   · 失败模式可控：本 DLL 加载失败 = 电路编译失败，**不会崩进程**
 *   · 恢复只需改回文件名
 *
 * 记录的内容（写到 OUT_DIR）
 * -------------------------
 *   hook_src_NNN.si   —— compile() 收到的 Simplex 源码（.si = Simplex）
 *   hook_out_NNN.bin  —— compile() 产出的机器码
 *   manifest.tsv      —— 一次 compile() 一行：seq / 时间 / flags / src 与产物的
 *                        文件名·长度·sha256 / Result 全 5 字段（十六进制）。
 *                        为什么另开一份而不写进 hook.log：hook.log 只记事件与
 *                        rewrite 配置，且它的行格式已被 bench_rewrite（数新行）
 *                        和 watch_freq（提 rewrite= 行）解析；flags 与 Result
 *                        全字段是「每次调用的结构化事实」，塞进去会搅混语义。
 *
 * 编号：**一次 compile() 调用取一个号，src 与 out 共用同一个号** ——
 *       hook_src_005.si 与 hook_out_005.bin 就是一对。计数器是本 DLL 的全局变量，**每次加载（游戏启动）都从 1 重新编号**，
 *       因此加载时会清空目录里的 .si/.bin/.tsv 与 hook.log（不含子目录），并把 OPT_DIR 里的
 *       中间产物（NNN.raw.bin / NNN.opt.bin / *.log）一并清掉 —— 两边的编号
 *       是同一套，只清一边就会新旧同号混在一起。
 *
 * 入口
 * ----
 * `opt.ini` 的 `[opt] compiler=` 选实现：`ref`（默认）/ `ours` / `ours_with_fallback`，
 * 语义见 `docs/specs/2026-10-15-simplexc-interfaces.md` §5；**每次** compile() 都写一条
 * `impl` 事件到 `hook.log`（含 ref —— 回退率需要分母），键 `impl` / `mode` / `result`，
 * 词表 `ref | ours | fallback | ours_failed` 与 manifest 的 `impl` 列同源。
 *
 * 失败路径：ours 段的失败点归到 §8 的分类串（`error` 事件 `stage=ours` + `kind=`；
 * 超时 `stage=ours_timeout`、熔断 `stage=ours_fault`），**并照常写 manifest**（`impl=ours_failed`
 * 或 `fallback`）；`ours` 段还有两个兜底：耗时超预算（默认 5 s）与 VEH 熔断（本进程内
 * 永久不再进 ours 段）。任何失败都返回形状合法的 Result，绝不把异常传给游戏。
 *
 * 契约（已由反汇编独立验证，2026-09-15 / 09-17 两次复核）
 * ------------------------------------------------------
 *   Result* compile(Result* out [rcx], NimStr* src [rdx], int flags [r8d])
 *   NimStr = {long long len; void* ptr}      字符数据在 ptr + 8（不是内联！）
 *   Result = {long long out_len; void* out_ptr; ...}   共 40 字节
 *   注意 out_len 的值等于**整个缓冲的长度**（含 8 字节头），不是机器码长度。
 *   qword[2]（out+16）= 产物内的**锚点偏移**（空源码 0x212F、RV32IM 0x215B、
 *   MIPS 0x2142）。它随产物平移，但**不保证落在指令边界上**（MIPS 那个就在
 *   "break point" 字符串中间），所以按「能映射」处理即可，别要求它在指令起点。
 *   缩短改写会平移它，必须同步更新，否则游戏拿到错位置（实测主频掉到 0.566
 *   后越界崩溃）。改写器把新偏移写在 NNN.entry.txt，由本层读回改 qword[2]。
 *
 * 编译
 * ----
 *   不再是「一个 gcc 单文件命令」：本文件仍是 **C**（不要改成 C++），但它链接我们的
 *   C++ 编译器核心（它与壳之间隔着后端接口 `native/backend/backend.h`）。
 *   构建入口：`python simplexc/tools/build.py simplexc_dll`（或部署入口
 *   `python tools/deploy_compile_hook.py build-deploy`，它转调同一个 target）。
 *   链接用 PATH 上的 g++（要 C++ 运行库），LLVM-C 的头与导入库由 CMake 的 `LLVMC::LLVMC`
 *   目标给（`simplexc/.deps/llvm`）；部署时**必须**把 `LLVM-C.dll` 一起拷进游戏目录（接口 §7）——
 *   CMake 已从 `simplexc/.deps/llvm/bin/` 拷到 `build/`，部署拿 `build/LLVM-C.dll`。
 *
 * 无第三方链接依赖：manifest.tsv 的 sha256 走系统 bcrypt.dll 的按需绑定
 *   （见 native/forward/forward.c 的 cng_bind / forward_sha256_hex），所以不用 -lbcrypt、
 *   也不 include <bcrypt.h>。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "forward.h"             /* 机制层（native/forward/ 静态库）*/
#include "paths.h"                /* 壳自己那两个路径（proj / stdlib）*/
#include "processor.h"            /* 编译后处理器接口 + 注册表里那一项的声明 */
#include "backend.h"              /* 编译器后端接口：compile() 只认这张表，不认具体实现 */

/* 路径：三层优先级 —— `opt.ini` 的 `[opt] toolkit_root`（有且非空）> 编译期宏 > `"."`。
 *
 * 为什么不再写死绝对路径：转发层住在**游戏目录**里，它无从知道仓库在哪
 * （`compile_real.dll` 能用自身模块路径推导，是因为它与我们同在游戏目录 —— 见
 * ensure_real）；而仓库位置一台机器一个值。现在由 CMake 传
 * `-DTC_TOOLKIT_ROOT=<仓库根>` 注入，源码里不再有机器相关的路径。
 *
 * 运行时那一层（`opt.ini` 的 `toolkit_root`）是给「库已经部署进游戏目录、还想换工作目录」
 * 用的：不必重编。
 *
 * clangd 不走 CMake、拿不到 `-D`，所以下面每个宏都必须有**能静态解析的默认值** ——
 * 占位 `"."`（进程当前目录），不能 `#error`。
 *
 * `OUT_DIR` / `OPT_DIR` / `OPT_INI` / `OPT_SCRIPT` / `HOOK_LOG_DIR` 仍然可以被 `-D` 覆盖：
 * 离线判据（simplexc/tools/hook_offline.py）靠它把工作目录隔离到 tmp/hook_offline/，
 * 不能碰活数据 —— 转发层加载时会清空 OUT_DIR / OPT_DIR（见 forward_purge_*），测试构建若共用
 * 真路径就会把游戏抓到的捕获和 tmp/hook/hook.log 一起洗掉。 */
#ifndef TC_TOOLKIT_ROOT
#define TC_TOOLKIT_ROOT "."
#endif
#ifndef OUT_DIR
#define OUT_DIR  TC_TOOLKIT_ROOT "\\tmp\\hook"
#endif

/* hook.log 的目录：默认就落在捕获目录（OUT_DIR = tmp/hook）里。
 *
 * 为什么单列一个宏：离线判据（simplexc/tools/hook_offline.py）从 case 的 opt/ 下读
 * 日志，得把它 -D 到那里的同一个位置；正式构建一个 -D 都不给，于是取默认值。 */
#ifndef HOOK_LOG_DIR
#define HOOK_LOG_DIR OUT_DIR
#endif

/* 产物改写器（MVP：把产物交给外部 Python 走一趟，再**就地**写回原缓冲） */
#ifndef OPT_DIR
#define OPT_DIR     TC_TOOLKIT_ROOT "\\tmp\\opt"
#endif
#ifndef OPT_PROJ
#define OPT_PROJ    TC_TOOLKIT_ROOT
#endif
#ifndef OPT_SCRIPT
#define OPT_SCRIPT  OPT_PROJ "\\tools\\perf_opt\\rewrite.py"
#endif
#ifndef OPT_INI
#define OPT_INI     OPT_PROJ "\\opt.ini"
#endif
/* stdlib 前缀：相对项目根（`OPT_PROJ`）的路径。它不在游戏目录里，所以必须靠这个宏推出来；
   读不到时后端报错（见 `native/backend/backend.h`），不会静默退硬编码。 */
#define STDLIB_PREFIX OPT_PROJ "\\simplexc\\corpus\\stdlib_prefix.si"
/* `PY_EXE` / `OPT_TIMEOUT` 是编译后处理器的事（native_internal.h），壳不碰；
 * `SEP` 在 forward.h（机制层也用）。 */

/* 壳自己的路径表（结构体在 paths.h）。定义**只在这里**：`hook_paths_init` 在本文件里解析一次，
 * 处理器只读，所以它不能是 static。机制用的那组在 `forward_get_paths()` 里。 */
toolkit_paths g_paths;

/* `dst = <dir>\<name>`，`dir` 末尾已带分隔符就不重复加。
 * 不直接用 `sprintf`：这条拼接会拿到 `opt.ini` 里人写的 root（长度不受我们控制）。 */
static void path_join(char* dst, size_t cap, const char* dir, const char* name) {
    size_t n = 0;
    while (dir[n] && n + 1 < cap) { dst[n] = dir[n]; n++; }
    if (n && dst[n - 1] != SEP && dst[n - 1] != '/' && n + 1 < cap) dst[n++] = (char)SEP;
    while (*name && n + 1 < cap) dst[n++] = *name++;
    dst[n] = 0;
}

/* 解析一次，之后只读：先按编译期宏摆好一组路径交给机制层，再用 `opt.ini` 的 `toolkit_root`
 * （有且非空）把它们整体搬到那个根下面。
 *
 * `toolkit_root` 这一段为什么留在壳里：它换的是**仓库根**，由此派生的捕获目录 / 中间产物目录 /
 * 改写器脚本 / stdlib 前缀全是本壳的业务；机制层只接受一组已经算好的路径（见 forward.h）。
 * hook.log 跟着**新的**捕获目录走：root 换到别处以后，日志留在旧目录里等于两边都对不上号。
 */
static BOOL hook_paths_init(void) {
    static char out_dir[MAX_PATH], tmp_dir[MAX_PATH], script[MAX_PATH];
    static char ini_override[MAX_PATH];
    forward_paths fp;
    fp.out_dir = OUT_DIR;
    fp.tmp_dir = OPT_DIR;
    fp.log_dir = HOOK_LOG_DIR;
    fp.ini_path = OPT_INI;
    fp.script = OPT_SCRIPT;

    // A private run must never purge the capture directories of the build tree.
    const DWORD ini_len = GetEnvironmentVariableA("TC_COMPILE_INI", ini_override, MAX_PATH);
    if (ini_len) {
        if (ini_len >= MAX_PATH) return FALSE;
        const DWORD attrs = GetFileAttributesA(ini_override);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return FALSE;
        fp.ini_path = ini_override;
    }

    lstrcpynA(g_paths.proj, OPT_PROJ, MAX_PATH);
    lstrcpynA(g_paths.stdlib, STDLIB_PREFIX, MAX_PATH);

    char root[MAX_PATH];
    root[0] = 0;
    const DWORD root_len = GetPrivateProfileStringA(
        "opt", "toolkit_root", "", root, sizeof(root), fp.ini_path);
    if (ini_len && (!root_len || root_len == sizeof(root) - 1)) return FALSE;
    if (root[0]) {
        lstrcpynA(g_paths.proj, root, MAX_PATH);
        path_join(out_dir, MAX_PATH, root, "tmp\\hook");
        path_join(tmp_dir, MAX_PATH, root, "tmp\\opt");
        /* 这里的默认值必须与 `OPT_SCRIPT` 宏同值 —— 否则 `toolkit_root` 一配就分叉：
           转发层去起一个不存在的脚本，改写器静默放弃（只能从 `hook.log` 的 error 行看出来）。 */
        path_join(script, MAX_PATH, root, "tools\\perf_opt\\rewrite.py");
        path_join(g_paths.stdlib, MAX_PATH, root, "simplexc\\corpus\\stdlib_prefix.si");
        fp.out_dir = out_dir;
        fp.tmp_dir = tmp_dir;
        fp.script = script;
        fp.log_dir = out_dir;      /* 与上面的 hook.log 同一条规则 */
    }
    forward_init(&fp);
    return TRUE;
}

typedef void* (*compile_fn)(void* out, void* src, int flags);
typedef void  (*void_fn)(void);

static HMODULE    g_real = NULL;
static compile_fn g_compile = NULL;

/* 编译后处理器注册表 —— 壳只按这张表跑，不认识任何具体处理器。
 * 「删掉编译后优化」= 移走 processor_rewrite.c + 删掉这一项（以及 processor.h 的 include），
 * 壳的正文没有第三处引用它：`init` / `process` 都由这张表间接调用。
 * 加处理器同理：写一个 TU、导出一个 `forward_processor`、在这里加一行。 */
static const forward_processor* const g_processors[] = { &processor_rewrite };

/* ---- 选实现：`opt.ini` 的 `[opt] compiler=`（见 docs/specs/…interfaces.md §5）
 *
 * 合法值只在 `resolve_compiler()` 里定义一次（“静默改值”远比报错难查，见 pitfalls）。
 * 读不到 / 非法 → **ref**：绝不能把「没配」当成「我们的实现」。
 */
static const char* resolve_compiler(void) {
    static char mode[32] = "";
    if (!forward_config_get("compiler", mode, sizeof(mode))) return "ref";
    if (lstrcmpA(mode, "ours") == 0) return "ours";
    if (lstrcmpA(mode, "ours_with_fallback") == 0) return "ours_with_fallback";
    return "ref";
}

/* ---- stdlib 前缀开关：`opt.ini` 的 `[opt] stdlib`（默认 **on**）
 *
 * on  = 编译时把 `simplexc/corpus/stdlib_prefix.si` 拼在源码前面 —— 参考编译器的 `compile()`
 *       内部就是自动这么做的，所以这才是真路径；
 * off = 走我们硬编码的 runtime（`sema/analyze.cc` 的 `prefix_funcs()` + `global_seed` + `#U64_HASH`）。
 *
 * **`compiler = ref` 时这个键无作用，而且这不是「碰巧没作用」**：`ref` 根本不进 ours 段，
 * 也就不叫自研后端（见 `compile()` 里选 `backend` 那一处）；参考编译器的前缀由它自己
 * 在内部拼，与我们这个键无关 —— 两边产物逐字节相同（离线判据里量过）。
 *
 * 读不到 / 非法 → on（真路径）；配的原样值由 `raw` 带回，整行入选 `impl` 行（`stdlib_raw=`）——
 * 写错（`of`）会看起来与 on 一样能编，日志里必须留下痕迹。 */
static int resolve_stdlib(char* raw, DWORD raw_cap) {
    if (!forward_config_get("stdlib", raw, raw_cap)) lstrcpynA(raw, "on", (int)raw_cap);
    return lstrcmpA(raw, "off") != 0;   /* 只有明确的 off 才关 */
}

/* 把 `s` 接到 `buf` 尾（显式截断，绝不越界）；返回新的已用长度。
 * 为什么不用 `sprintf`/`strcat`：拼进去的是用户源码里的名字，长度不受我们控制；
 * 而 `strcat` 还要先手算 `strlen`，那正是最容易算错的地方。 */
static size_t append_str(char* buf, size_t cap, size_t used, const char* s) {
    while (*s && used + 1 < cap) buf[used++] = *s++;
    buf[used] = 0;
    return used;
}

/* `ours` 模式的失败 Result（以及回退模式下**故意不转交**的那一类）：**必须给非 0 的 out[3]**，
 * 否则游戏会走成功路径、在 jit 里因 len<=0 抛 index error（见 docs/facts.md）。返回值的形状由
 * 游戏自己拼，这里返回 NULL 即可（真正决定走向的是 out[3]）。
 *
 * 内容 = `ours: ` + §8 分类串（接口冻结版 1 §5）+ ` @ ` + 三轴诊断（有的话）—— 回退率报告按
 * 前缀分类；诊断串是给**人**看的（游戏是 GUI 进程，看不到我们的 stderr，只有这条路能出去）。
 * 诊断串由调用方从后端取（`backend->last_error()`）再传进来：它属于那次编译，壳不存第二份。 */
static void ours_fail_result(void* out, long long seq, const char* kind, const char* detail) {
    char why[768];
    size_t n = append_str(why, sizeof why, 0, "ours: ");
    n = append_str(why, sizeof why, n, kind ? kind : KIND_INTERNAL);
    if (detail && detail[0]) {
        n = append_str(why, sizeof why, n, " @ ");
        n = append_str(why, sizeof why, n, detail);
    }
    unsigned long long* desc = (unsigned long long*)malloc(n + 9);
    if (!desc) return;
    desc[0] = ((unsigned long long)n) | (1ULL << 62);   /* bit62 → 游戏不 free */
    memcpy((char*)desc + 8, why, n + 1);
    *(long long*)((char*)out + 0) = 0;
    *(void**)((char*)out + 8) = NULL;
    *(long long*)((char*)out + 16) = 0;
    *(long long*)((char*)out + 24) = (long long)n;
    *(void**)((char*)out + 32) = (char*)desc + 8;
    (void)seq;
}

static void ensure_real(void) {
    static int fail_logged = 0;
    /* 延迟加载：绝不能在 DllMain 里 LoadLibrary（loader lock 会死锁）。
       找模块那一段（按自身路径推）在 `forward_real_symbol` 里，两份转发壳共用同一套。 */
    if (g_real) return;
    void* sym = forward_real_symbol(REAL_DLL, "compile");
    DWORD err = GetLastError();        /* 取模块句柄会覆盖它，先接下来 */
    /* 模块已由上面加载进来，按基名再取一次拿到的是同一份（没加载成功就是 NULL —— 于是下次
       调用会重试，和以前一样）。NimMain / NimDestroyGlobals 要从它取符号。 */
    g_real = GetModuleHandleA(REAL_DLL);
    g_compile = (compile_fn)sym;
    /* 加载失败以前**零记录**：`compile()` 里 `if (!g_compile) return NULL` 不给 out 写任何字段，
       hook.log 也没有行 —— 游戏按 out[3]==0 判成功，于是「我们的部署错了」被记成「什么都没发生」
       （P3）。这里补一行，带 Win32 错误码（126 找不到文件 / 193 位数不对 / 127 没有 compile
       导出）；只记一次 —— NimMain / NimDestroyGlobals 也会走到本函数，否则每次调用都添一行。 */
    if (!g_compile && !fail_logged) {
        char kv[160];
        fail_logged = 1;
        snprintf(kv, sizeof kv, "stage=ensure_real\tkind=%s\tdetail=%s err=%lu",
                 KIND_INTERNAL, REAL_DLL, (unsigned long)err);
        forward_log(0, "error", kv);
    }
}

/* 追加一行 manifest.tsv：把一次 compile() 的四样东西串起来 ——
 * flags（游戏传入的真值，之前从未落盘）、src 与产物的指纹、Result 全 5 字段。
 *
 * 列（制表符分隔，首行表头）：
 *   seq time flags src src_len src_sha256 out out_len out_sha256 r0 r1 r2 r3 r4
 * r0..r4 是 Result 的 qword[0..4]（40 字节），r0 = 缓冲总长、r1 = 缓冲指针、
 * r2 = 锚点偏移；r3/r4 到 2026-10 为止没人读过，记下来就是为了看编译器是否初始化它们
 * —— 离线实测被写成 0（调用方缓冲预先填 0xCC 哨兵，读回来仍是 0，不是残留）。
 *
 * 必须在注册表里的处理器（`g_processors[]`，当前只有 `processor_rewrite`）跑完才调用：
 * 那时 r2 才是交给游戏的**最终**锚点。
 * 任何一步失败都静默跳过（与 forward_dump / forward_log 同一风格）。
 */
static void manifest_line(LONG seq, int flags,
                          const char* src_name, long long src_len, const char* src_sha,
                          const char* out_name, long long out_len, const char* out_sha,
                          const void* out, const char* impl, const char* stdlib) {
    if (!out) return;                      /* 没有 out 缓冲就没什么可记 */
    const char* dir = forward_get_paths()->out_dir;
    CreateDirectoryA(dir, NULL);
    char path[MAX_PATH];
    sprintf(path, "%s%cmanifest.tsv", dir, SEP);
    int fresh = GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES;
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    const long long* r = (const long long*)out;
    char line[512];
    int n = 0;
    if (fresh)
        n += sprintf(line + n, "seq\ttime\tflags\tsrc\tsrc_len\tsrc_sha256"
                               "\tout\tout_len\tout_sha256\tr0\tr1\tr2\tr3\tr4\timpl\tstdlib\r\n");
    n += sprintf(line + n,
                 "%03ld\t%04d-%02d-%02d %02d:%02d:%02d\t0x%X\t%s\t%lld\t%s\t%s\t%lld\t%s"
                 "\t0x%016llX\t0x%016llX\t0x%016llX\t0x%016llX\t0x%016llX\t%s\t%s\r\n",
                 seq, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                 (unsigned)flags, src_name, src_len, src_sha, out_name, out_len, out_sha,
                 (unsigned long long)r[0], (unsigned long long)r[1],
                 (unsigned long long)r[2], (unsigned long long)r[3],
                 (unsigned long long)r[4], impl ? impl : "-", stdlib ? stdlib : "-");
    DWORD w = 0;
    WriteFile(h, line, (DWORD)n, &w, NULL);
    CloseHandle(h);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)hinst;
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        /* 路径先解析：下面两个清理清哪个目录全看它（`opt.ini` 的 `toolkit_root` 只在这里
           读一次，之后每次 compile() 用同一组值）。 */
        if (!hook_paths_init()) return FALSE;
        forward_purge_captures();
        forward_purge_tmp();
    }
    return TRUE;
}

__declspec(dllexport) void* compile(void* out, void* src, int flags) {
    ensure_real();
        /* **一次调用取一个号**，src 与 out 共用 —— 这样 hook_src_NNN.si 与
       hook_out_NNN.bin 编号相同，一眼看出一对。早先的实现是在 dump 里各自
       取号，于是编号成了 src_001/out_002、src_003/out_004…，配对要看「-1」。 */
    LONG seq = forward_next_seq();
    const void* sp = NULL;                 /* 源码数据（ptr + 8）与长度，留给 manifest */
    long long slen = 0;
    int s_wrote = 0;
    if (src) {
        long long len = *(long long*)src;
        void* ptr = *(void**)((char*)src + 8);
        if (ptr) {
            sp = (const char*)ptr + 8;     /* 数据在 ptr + 8 */
            slen = len;
            s_wrote = forward_dump("src", ".si", sp, len, seq);
        }
    }
    if (!g_compile) return NULL;

    /* 选实现：`ref` 与自研实现是同一张表的两份实例，下面只按 `backend` 调 —— 本文件里「哪个实现」
       只有这一处判断（`compiler=` 的合法值只在 `resolve_compiler` 定义）。
       §5 的词表与三种模式一一对应（左列与 `impl=` 这次**同词**：两者是两个轴（`mode=` 是
       配了什么，`impl=` 是实际走了哪个），但词表变更时得一起改，见接口 §5）：
     *   ref             → impl=ref        result=ref（**每次调用都记**，回退率要分母）
     *   ours 成功       → impl=ours       result=ok
     *   fallback 成功   → impl=fallback   result=ref
     *   ours 失败       → impl=ours_failed result=fail
     * 熔断由后端自己管（它返回 KIND_FAULT、不再进自己那段），壳只按分类串走。 */
    const char* mode = resolve_compiler();
    const int ref_mode = lstrcmpA(mode, "ref") == 0;
    const compiler_backend* backend = ref_mode ? &backend_ref : &backend_simplexc;
    /* stdlib 开关：`compiler = ref` 时它仍然被读、也被记，但对产物**无作用** —— 原实现自己
       在内部拼前缀（ref 后端忽略这个形参，见 backend.h）。 */
    char stdlib_raw[16];
    const int stdlib_on = resolve_stdlib(stdlib_raw, sizeof stdlib_raw);
    const char* stdlib = stdlib_on ? "on" : "off";
    const char* impl = NULL;
    const char* result = NULL;
    const char* kind = NULL;               /* §8 分类串；NULL = 没失败 */
    const char* detail = NULL;             /* 后端的诊断串，与这次调用同寿（见 backend.h）*/
    int ours_ok = 0, ours_attempted = 0, guard_installed = 0, need_reference = 0;
    unsigned long long budget_ms = 0;
    backend_run br;
    memset(&br, 0, sizeof br);
    void* ret = NULL;

    if (!out && !ref_mode) {
        /* 没有 out 缓冲（无处写产物）：不叫后端，直接算内部错。ref 那条路 HEAD 里连
           out == NULL 也照调，这里不改那个行为。 */
        kind = KIND_INTERNAL;
    } else {
        kind = backend->run(out, (const char*)sp, slen, src,
                            stdlib_on ? g_paths.stdlib : NULL, flags, &br);
        ret = br.ret;                      /* ref 模式：原实现的返回值原样回给游戏 */
        detail = backend->last_error();
        ours_attempted = br.attempted;
        guard_installed = br.guard_installed;
        budget_ms = br.budget_ms;
        ours_ok = !ref_mode && kind == NULL;
    }

    if (ref_mode) {
        impl = "ref"; result = "ref";
    } else if (ours_ok) {
        impl = "ours"; result = "ok";
    } else if (lstrcmpA(mode, "ours") == 0) {
        impl = "ours_failed"; result = "fail";
    }
    /* 回退模式下还有一类**故意不转交**的失败：`UserError` = 用户能自己改对的源码错。
       为什么：转交只会白跑一次参考编译，而且往回退率的分母里偷一个「我们的 bug」——
       回退率是关掉回退的唯一量化依据。其余分类（未实现 / `OurBug` / 超时 / 熔断）照旧转交：
       那几档确实是「我们不行」，让原版顶上是对的。 */
    else if (kind && lstrcmpA(kind, KIND_USER_ERROR) == 0) {
        impl = "ours_failed"; result = "fail";
    } else {
        impl = "fallback"; result = "ref"; need_reference = 1;
    }

    /* 编译期的**非致命观察**（解析期 notes、「不可达 def 被跳过」）以前在编译路径上没有任何
       消费者：C++ 侧只往一个没人读的 `stats.warnings` 里写，而游戏是 GUI 进程、看不到我们的
       stderr —— 于是「这里被略过了什么」查不到（P2/P6）。这里落一行：事件名用 `warn`（不是
       `error`），回退率按 `error` 行统计，不会被这些条目污染。`detail=` 与 `error` 行同形，
       消费者忽略不认识的事件名。 */
    if (ours_attempted) {
        const char* warns = backend->last_warnings();
        if (warns && warns[0]) {
            char kvw[260]; /* `forward_log` 行缓冲 320 减固定前缀后的额度；超了由 snprintf 截断 */
            snprintf(kvw, sizeof kvw, "detail=%s", warns);
            forward_log(seq, "warn", kvw);
        }
    }

    /* 失败先记账。为什么放在这里而不是各自的 return 点上：早先版本 ours 失败直接
       return，manifest 写在下面的 `if (out)` 块里够不到 —— 按 manifest 统计回退率会
       漏掉**全部** ours 失败。
       超时/熔断用各自的 stage 名（§5），其余分类用 stage=ours + kind=分类串。 */
    if (kind) {
        const char* stage = "ours";
        if (lstrcmpA(kind, KIND_TIMEOUT) == 0)      stage = "ours_timeout";
        else if (lstrcmpA(kind, KIND_FAULT) == 0)   stage = "ours_fault";
        /* `detail=` 是三轴诊断（`sema/用户源码错 第 12 行：…`）：stderr 只有开发机看得到，
           游戏在别人的机器上跑，而「哪一行、哪个阶段」全在这一串里。缓冲 200 是 `forward_log`
           行缓冲（320）的上限减去固定前缀后剩下的额度，超了就在这里截断，不让它冲爆那边。 */
        char kve[200];
        size_t used = append_str(kve, sizeof kve, 0, "stage=");
        used = append_str(kve, sizeof kve, used, stage);
        used = append_str(kve, sizeof kve, used, "\tkind=");
        used = append_str(kve, sizeof kve, used, kind);
        if (detail && detail[0]) {
            used = append_str(kve, sizeof kve, used, "\tdetail=");
            used = append_str(kve, sizeof kve, used, detail);
        }
        forward_log(seq, "error", kve);
    }

    /* 走向：ours 模式下「故意不转交」的失败要给游戏一个形状合法的失败 Result；需要原实现的
       另一条路（ours 失败后的回退）也走 `&backend_ref` —— ref 模式那一趟在上面已经调过了。 */
    if (!ref_mode && !ours_ok && !need_reference) {
        if (out) ours_fail_result(out, seq, kind, detail);
        ret = NULL;
    } else if (need_reference) {
        backend_run rr;
        memset(&rr, 0, sizeof rr);
        backend_ref.run(out, (const char*)sp, slen, src,
                         stdlib_on ? g_paths.stdlib : NULL, flags, &rr);
        ret = rr.ret;
    }

    long long olen = 0;
    void* optr = NULL;
    /* 这趟过不过改写器。改写器是给**参考产物**准备的（它按参考实现的指令形状做等长改写）：
       我们自己的产物不过它 —— 否则就是拿别人尺子改自己的衣服。产物要等参考实现返回才存在，
       所以判定只能放在这里；`impl` 行的 `rewrite=` 依赖它。 */
    int rewrote = 0;
    if (out) {
        olen = *(long long*)out;
        optr = *(void**)((char*)out + 8);
        rewrote = optr != NULL && !ours_ok;
    }
    char rewrite_mode[32] = "";
    if (rewrote) {
        /* 读 rewrite 配置：**这里不判断合法性，连字符集也不查** —— 合法值集合只在
           改写器的 VALID_MODES 定义一次。这边要是也维护一份，漏一个值就会像
           2026-10-05 的 short_cse 那样被静默改写成 on（hook.log 标 on、改写器实跑
           short_cse，两份日志对不上）。值为空就不传 --mode，让改写器自己读 opt.ini。 */
        forward_config_get("rewrite", rewrite_mode, sizeof(rewrite_mode));
    }

    /* impl 行落在这里 —— 编译之后、改写之前。为什么不能更早：`rewrite=` 必须是**事实**
       （有产物且没走自研实现才会起改写器），而产物要等参考实现返回才存在，写早了只能靠猜。
       猜错就会给没起改写器的那趟也标上 `rewrite=`，而「有 `rewrite=` = 起了改写器」是
       `tools/freq/products.py` 的归因判据。代价：参考实现真 abort 掉这一趟就没有 `impl`
       行（hook.log 只加不改，写出去的行补不了），那一趟同样没有 dump 与 manifest。 */
    {
        char kvi[224];
        int n = sprintf(kvi, "impl=%s\tmode=%s\tresult=%s\tstdlib=%s", impl, mode, result, stdlib);
        /* 原样值只在它不被认出来时多记一个键：`stdlib = of` 会静默当 on 用（能编、产物一样），
           而开/关的产物**字节与符号表都不同**，事后归因只靠这一行。 */
        if (lstrcmpA(stdlib_raw, stdlib) != 0) n += sprintf(kvi + n, "\tstdlib_raw=%s", stdlib_raw);
        if (ours_attempted) n += sprintf(kvi + n, "\tbudget_ms=%llu", budget_ms);
        if (guard_installed) n += sprintf(kvi + n, "\tguard=veh");
        /* `rewrite=` 只在起了改写器的这趟带 —— 「有 `rewrite=` = 起了改写器」是归因判据。
           值是**配置值**，与传给 `--mode` 的同源；空值写 `(空)`。 */
        if (rewrote) n += sprintf(kvi + n, "\trewrite=%s", rewrite_mode[0] ? rewrite_mode : "(空)");
        forward_log(seq, "impl", kvi);
    }

    if (out) {
        int o_wrote = 0;
        if (optr) {
            o_wrote = forward_dump("out", ".bin", optr, olen, seq);
            if (rewrote) {
                for (size_t i = 0; i < sizeof g_processors / sizeof g_processors[0]; i++) {
                    g_processors[i]->init(rewrite_mode);
                    g_processors[i]->process(optr, olen, seq, out);
                }
            }
        }
        char ssha[65] = "-", osha[65] = "-", sname[32] = "-", oname[32] = "-";
        if (s_wrote) {
            sprintf(sname, "hook_src_%03ld.si", seq);
            forward_sha256_hex(sp, slen, ssha);
        }
        if (o_wrote) {
            sprintf(oname, "hook_out_%03ld.bin", seq);
            forward_sha256_hex(optr, olen, osha);
        }
        manifest_line(seq, flags, sname, slen, ssha, oname, olen, osha, out, impl, stdlib);
    }
    return ret;
}

__declspec(dllexport) void NimMain(void) {
    ensure_real();
    if (!g_real) return;
    void_fn f = (void_fn)GetProcAddress(g_real, "NimMain");
    if (f) f();
}

__declspec(dllexport) void NimDestroyGlobals(void) {
    ensure_real();
    if (!g_real) return;
    void_fn f = (void_fn)GetProcAddress(g_real, "NimDestroyGlobals");
    if (f) f();
}
