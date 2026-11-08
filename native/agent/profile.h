/* agent 的 target 画像：读 loader 写在 cfg 同目录的 `agent.profile`（内容是画像 JSON 的绝对
 * 路径），只取 agent 真正要用的字段（设计 §6.1 target 表 / §9 画像）。
 *
 * 为什么自己写解析而不带一个 JSON 库：一个进程读一次、字段固定，带库要多一层依赖和一堆 agent
 * 用不上的类型；而失败处置是固定的 —— 一个 hook 都不装（§10 不静默降级），所以解析器只需要
 * 给出原因码，不需要恢复能力。反过来也不能宽松：字段缺了/类型不对就报错，不猜默认值，
 * 猜出来的 RVA 会指向别处。
 *
 * 只读不落盘：这里不写 `hook.log`、不碰 `tmp/`、不碰 `compile.dll`。
 */
#ifndef AGENT_PROFILE_H
#define AGENT_PROFILE_H

#include <stddef.h>
#include <stdint.h>

/* 上限都取「装得下当前生成器写出来的表，又小到能放在静态内存里」：target 超过这个数说明
   画像不是我们认得的形状，报错比截断安全（`tools/agent_profile.py` 现在写 3 条）。 */
#define AGENT_PROFILE_MAX_TARGETS 16
#define AGENT_PROFILE_ID_MAX 65         /* sha256 十六进制 + NUL */
#define AGENT_PROFILE_NAME_MAX 48       /* §6.1 的 target 名（hook.install 只接受名字） */
#define AGENT_PROFILE_MODULE_MAX 64     /* 模块文件名（EXE 或 game_engine.dll），`module` 字段 */
#define AGENT_PROFILE_COFF_NAME_MAX 128 /* 精确符号名，带模型/模块前缀 */
#define AGENT_PROFILE_PROLOGUE_MAX 16   /* 入口改写从 5 字节起；16 是「够长且仍然小」 */
#define AGENT_PROFILE_KEY_MAX 48        /* 字段名：未知字段要能跳过，不能被长度卡住 */

/* 画像 `modules` 里的 EXE 键名，同时也是 target 的 `module` 字段在主模块上的写法：
   两者相同就说明 RVA 相对主模块（`GetModuleHandleA(NULL)`）。 */
#define AGENT_PROFILE_EXE_MODULE "Turing Complete.exe"

#define AGENT_PROFILE_OK 0
#define AGENT_PROFILE_ERR_PATH 1  /* agent.profile 打不开 / 内容不是绝对路径 / 路径装不下 */
#define AGENT_PROFILE_ERR_READ 2  /* 画像文件打不开、读不完、超过上限 */
#define AGENT_PROFILE_ERR_JSON 3  /* 不是合法 JSON（含尾部还有多余内容） */
#define AGENT_PROFILE_ERR_SHAPE 4 /* JSON 合法但缺字段 / 类型不对 / 一个 target 都没有 */

/* 一个 target 在 agent 里的全部信息。`module` 是 `rva` 相对的模块名（§6.2 装 hook 前先
   按它取模块基址）；`coff_name` 是那个模块内定位到的精确名字 —— EXE 是 Nim 的 COFF 名，
   `game_engine.dll` 这种没有符号表的模块是**导出名**（画像 `symbol_source` 记的是哪一种）。
   `prologue` 存字节而不是十六进制串：装 hook 时要比对入口的原字节（§6.2），转换只在这一处
   做一次。`hookable` 原样照抄画像的判断 —— agent 不重新判断（那等于第二个地方定义「能
   不能搬移」）。 */
typedef struct {
    char name[AGENT_PROFILE_NAME_MAX];
    char module[AGENT_PROFILE_MODULE_MAX];
    char coff_name[AGENT_PROFILE_COFF_NAME_MAX];
    uint64_t rva;
    unsigned char prologue[AGENT_PROFILE_PROLOGUE_MAX];
    size_t prologue_len;
    int hookable;
    int call_allowed;
} agent_target;

typedef struct {
    char profile_id[AGENT_PROFILE_ID_MAX];
    uint32_t exe_size_of_image;
    uint32_t exe_time_date_stamp;
    uint32_t exe_checksum;
    int has_exe_identity;
    agent_target targets[AGENT_PROFILE_MAX_TARGETS];
    size_t target_count;
} agent_profile;

/* 读 `marker_path`（内容是画像 JSON 的绝对路径）并解析成当前画像。
   返回 AGENT_PROFILE_OK = 可用；其余 = 原因码。失败时不留半份画像：
   `agent_profile_current()` 变回 NULL，调用方据此一个 hook 都不装。 */
int agent_profile_load(const char* marker_path);

/* 最近一次 `agent_profile_load` 的结果码（成功加载过也是 AGENT_PROFILE_OK）。 */
int agent_profile_state(void);

/* 当前画像；没加载成功时 NULL。 */
const agent_profile* agent_profile_current(void);

/* 原因码 → 短 ASCII token，写进 status / 面包屑用（不含空格与引号，免得再转义一次）。 */
const char* agent_profile_reason(int code);

#endif
