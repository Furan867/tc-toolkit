/* 画像文件的读取与最小 JSON 解析（设计 §6.1 target 表 / §9 画像）。见 profile.h 里
 * 「为什么自己写、为什么不能宽松」。
 *
 * 两遍扫描：第一遍只校验 JSON 语法（整份 + 尾部不能再有东西），第二遍才按字段取值。
 * 分开之后第二遍不必再区分「语法坏了」和「形状不对」—— 前者根本走不到第二遍，原因码不会互相串。
 */
#include "profile.h"

#include <windows.h>

#include <string.h>

/* 现在的画像 3 KiB 量级（3 条 target）；超过这个数的文件不是生成器写的，不读。 */
#define PROFILE_FILE_MAX (64u * 1024u)
/* target 内部只有两层对象/数组；更深的嵌套只可能是坏文件，递归要有个头。 */
#define PROFILE_NEST_MAX 32

typedef struct {
    const char* p;
    const char* end;
} cursor;

/* ---------------------------------------------------------------- JSON 扫描 */

static int is_space(unsigned char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

static int is_digit(unsigned char ch) { return ch >= '0' && ch <= '9'; }

static int hex_digit(unsigned char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static void skip_ws(cursor* c) {
    while (c->p < c->end && is_space((unsigned char)*c->p)) ++c->p;
}

/* 跳过空白后吃掉 `want`（吃掉才算匹配上）。 */
static int take_char(cursor* c, char want) {
    skip_ws(c);
    if (c->p >= c->end || *c->p != want) return 0;
    ++c->p;
    return 1;
}

static int skip_string(cursor* c) {
    if (c->p >= c->end || *c->p != '"') return 0;
    ++c->p;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') return 1;
        if (ch < 0x20) return 0; /* 未转义的控制字符：JSON 不允许 */
        if (ch != '\\') continue;
        if (c->p >= c->end) return 0;
        char esc = *c->p++;
        if (esc == 'u') {
            for (int i = 0; i < 4; ++i) {
                if (c->p >= c->end || hex_digit((unsigned char)*c->p) < 0) return 0;
                ++c->p;
            }
        } else if (strchr("\"\\/bfnrt", esc) == NULL) {
            return 0;
        }
    }
    return 0;
}

/* 字面量（true/false/null）：必须整词匹配，`trueX` 不算。 */
static int skip_literal(cursor* c, const char* text) {
    size_t len = strlen(text);
    if ((size_t)(c->end - c->p) < len || memcmp(c->p, text, len) != 0) return 0;
    c->p += len;
    return 1;
}

static int skip_number(cursor* c) {
    if (c->p < c->end && *c->p == '-') ++c->p;
    if (c->p >= c->end || !is_digit((unsigned char)*c->p)) return 0;
    while (c->p < c->end && is_digit((unsigned char)*c->p)) ++c->p;
    if (c->p < c->end && *c->p == '.') {
        ++c->p;
        if (c->p >= c->end || !is_digit((unsigned char)*c->p)) return 0;
        while (c->p < c->end && is_digit((unsigned char)*c->p)) ++c->p;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        ++c->p;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) ++c->p;
        if (c->p >= c->end || !is_digit((unsigned char)*c->p)) return 0;
        while (c->p < c->end && is_digit((unsigned char)*c->p)) ++c->p;
    }
    return 1;
}

static int skip_value(cursor* c, int depth);

static int skip_object(cursor* c, int depth) {
    if (!take_char(c, '{')) return 0;
    skip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        ++c->p;
        return 1;
    }
    for (;;) {
        /* `skip_string` 自己不吃空白（它是「此刻就在引号上」的检查），所以逗号后面这一处
           必须补 skip_ws —— 格式化过的画像（每条一行、逗号后有空格）全走这里。 */
        skip_ws(c);
        if (!skip_string(c)) return 0;
        if (!take_char(c, ':')) return 0;
        if (!skip_value(c, depth + 1)) return 0;
        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') {
            ++c->p;
            continue;
        }
        if (*c->p == '}') {
            ++c->p;
            return 1;
        }
        return 0;
    }
}

static int skip_array(cursor* c, int depth) {
    if (!take_char(c, '[')) return 0;
    skip_ws(c);
    if (c->p < c->end && *c->p == ']') {
        ++c->p;
        return 1;
    }
    for (;;) {
        if (!skip_value(c, depth + 1)) return 0;
        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') {
            ++c->p;
            continue;
        }
        if (*c->p == ']') {
            ++c->p;
            return 1;
        }
        return 0;
    }
}

static int skip_value(cursor* c, int depth) {
    if (depth > PROFILE_NEST_MAX) return 0;
    skip_ws(c);
    if (c->p >= c->end) return 0;
    switch (*c->p) {
    case '{': return skip_object(c, depth);
    case '[': return skip_array(c, depth);
    case '"': return skip_string(c);
    case 't': return skip_literal(c, "true");
    case 'f': return skip_literal(c, "false");
    case 'n': return skip_literal(c, "null");
    default: return skip_number(c);
    }
}

/* ---------------------------------------------------------------- 取值 */

/* 取一个字符串值。**不接受转义**：要取的六个字段（名字、COFF 名、RVA、prologue）都是生成器
   写出的 ASCII 标识符/十六进制，出现转义说明这份文件不是我们认得的形状 —— 报错，不猜。 */
static int capture_string(cursor* c, char* out, size_t cap) {
    skip_ws(c);
    if (c->p >= c->end || *c->p != '"') return 0;
    ++c->p;
    size_t used = 0;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') {
            out[used] = '\0';
            return 1;
        }
        if (ch == '\\' || ch < 0x20) return 0;
        if (used + 1 >= cap) return 0;
        out[used++] = (char)ch;
    }
    return 0;
}

/* 非负十进制整数（prologue_len）：小数或指数说明形状变了，不当成整数硬读。 */
static int capture_uint(cursor* c, unsigned* out) {
    skip_ws(c);
    if (c->p >= c->end || !is_digit((unsigned char)*c->p)) return 0;
    unsigned long value = 0;
    while (c->p < c->end && is_digit((unsigned char)*c->p)) {
        value = value * 10 + (unsigned long)(*c->p - '0');
        if (value > 0xfffful) return 0;
        ++c->p;
    }
    *out = (unsigned)value;
    return 1;
}

/* 画像的模块头字段是十进制 u32（不是 prologue_len 那种 <=0xffff 的小整数）。 */
static int capture_u32(cursor* c, uint32_t* out) {
    skip_ws(c);
    if (c->p >= c->end || !is_digit((unsigned char)*c->p)) return 0;
    uint64_t value = 0;
    while (c->p < c->end && is_digit((unsigned char)*c->p)) {
        value = value * 10 + (uint64_t)(*c->p - '0');
        if (value > UINT32_MAX) return 0;
        ++c->p;
    }
    *out = (uint32_t)value;
    return 1;
}

static int capture_bool(cursor* c, int* out) {
    skip_ws(c);
    if (c->p >= c->end) return 0;
    if (*c->p == 't') {
        if (!skip_literal(c, "true")) return 0;
        *out = 1;
        return 1;
    }
    if (*c->p == 'f') {
        if (!skip_literal(c, "false")) return 0;
        *out = 0;
        return 1;
    }
    return 0;
}

/* `rva` 在画像里固定是 `"0x…"`（生成器用 `hex(rva)`）：只认这一种拼写。顺手也就把「十进制」
   「带负号」「尾部有垃圾」这些第二种写法挡在外面（两种拼写就是两个定义，读错会指向别处）。 */
static int capture_hex_u64(cursor* c, uint64_t* out) {
    char text[24];
    if (!capture_string(c, text, sizeof text)) return 0;
    if (text[0] != '0' || (text[1] != 'x' && text[1] != 'X') || text[2] == '\0') return 0;
    uint64_t value = 0;
    for (const char* p = text + 2; *p != '\0'; ++p) {
        int digit = hex_digit((unsigned char)*p);
        if (digit < 0 || value > (UINT64_MAX >> 4)) return 0;
        value = (value << 4) | (uint64_t)digit;
    }
    *out = value;
    return 1;
}

/* ---------------------------------------------------------------- 画像结构 */

/* 一个 target 对象。只取七个字段，其余（`note` / `symbol_source` / `symbol_candidates` /
   `coff_name_pattern` / `hook_blockers` …）整段跳过：那些属于 Python 侧生成器，agent 不
   解读也不存。`module` 要取——RVA 相对哪个模块是装 hook 的前提（§6.2）。 */
static int parse_target(cursor* c, agent_target* target) {
    char hex[2 * AGENT_PROFILE_PROLOGUE_MAX + 1];
    int have_module = 0;
    int have_coff = 0;
    int have_rva = 0;
    int have_len = 0;
    int have_hex = 0;
    int have_hookable = 0;

    if (!take_char(c, '{')) return 0;
    skip_ws(c);
    if (c->p < c->end && *c->p == '}') return 0; /* 空对象：七个字段一个都没有 */

    for (;;) {
        char key[AGENT_PROFILE_KEY_MAX];
        if (!capture_string(c, key, sizeof key)) return 0;
        if (!take_char(c, ':')) return 0;
        if (strcmp(key, "module") == 0) {
            if (!capture_string(c, target->module, sizeof target->module)) return 0;
            have_module = target->module[0] != '\0';
            if (!have_module) return 0;
        } else if (strcmp(key, "coff_name") == 0) {
            if (!capture_string(c, target->coff_name, sizeof target->coff_name)) return 0;
            have_coff = target->coff_name[0] != '\0';
            if (!have_coff) return 0;
        } else if (strcmp(key, "rva") == 0) {
            if (!capture_hex_u64(c, &target->rva)) return 0;
            have_rva = 1;
        } else if (strcmp(key, "prologue_len") == 0) {
            unsigned len = 0;
            if (!capture_uint(c, &len)) return 0;
            if (len > AGENT_PROFILE_PROLOGUE_MAX) return 0;
            target->prologue_len = len;
            have_len = 1;
        } else if (strcmp(key, "prologue_hex") == 0) {
            if (!capture_string(c, hex, sizeof hex)) return 0;
            have_hex = 1;
        } else if (strcmp(key, "hookable") == 0) {
            if (!capture_bool(c, &target->hookable)) return 0;
            have_hookable = 1;
        } else if (strcmp(key, "call_allowed") == 0) {
            if (!capture_bool(c, &target->call_allowed)) return 0;
        } else if (!skip_value(c, 2)) {
            return 0;
        }

        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') {
            ++c->p;
            continue;
        }
        if (*c->p == '}') {
            ++c->p;
            break;
        }
        return 0;
    }

    if (!have_module || !have_coff || !have_rva || !have_len || !have_hex || !have_hookable)
        return 0;
    /* 两个 prologue 字段互相印证：长度对不上就不知道哪个是真的，不猜（§6.2 靠这段字节判可搬移）。
       `prologue_len == 0` 配上空串是合法值 —— 那是生成器判「入口不可用」的写法。 */
    size_t hex_len = strlen(hex);
    if (hex_len != 2 * target->prologue_len) return 0;
    for (size_t i = 0; i < target->prologue_len; ++i) {
        int hi = hex_digit((unsigned char)hex[2 * i]);
        int lo = hex_digit((unsigned char)hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return 0;
        target->prologue[i] = (unsigned char)((hi << 4) | lo);
    }
    return 1;
}

/* `modules.Turing Complete.exe` 的 PE 元组：agent 在装 hook 前拿进程内 EXE 头比对，
   不匹配就一个 hook 都不装（§9）。只读这一项，另外两个模块留给 Python 画像校验。 */
static int parse_exe_module(cursor* c, agent_profile* out) {
    int have_size = 0, have_time = 0, have_sum = 0;
    if (!take_char(c, '{')) return 0;
    for (;;) {
        char key[AGENT_PROFILE_KEY_MAX];
        if (!capture_string(c, key, sizeof key)) return 0;
        if (!take_char(c, ':')) return 0;
        if (strcmp(key, "size_of_image") == 0) {
            if (!capture_u32(c, &out->exe_size_of_image)) return 0;
            have_size = 1;
        } else if (strcmp(key, "time_date_stamp") == 0) {
            if (!capture_u32(c, &out->exe_time_date_stamp)) return 0;
            have_time = 1;
        } else if (strcmp(key, "checksum") == 0) {
            if (!capture_u32(c, &out->exe_checksum)) return 0;
            have_sum = 1;
        } else if (!skip_value(c, 2)) {
            return 0;
        }
        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') {
            ++c->p;
            continue;
        }
        if (*c->p == '}') {
            ++c->p;
            break;
        }
        return 0;
    }
    if (!have_size || !have_time || !have_sum) return 0;
    out->has_exe_identity = 1;
    return 1;
}

static int parse_modules(cursor* c, agent_profile* out) {
    if (!take_char(c, '{')) return 0;
    for (;;) {
        char key[AGENT_PROFILE_KEY_MAX];
        if (!capture_string(c, key, sizeof key)) return 0;
        if (!take_char(c, ':')) return 0;
        if (strcmp(key, AGENT_PROFILE_EXE_MODULE) == 0) {
            if (!parse_exe_module(c, out)) return 0;
        } else if (!skip_value(c, 1)) {
            return 0;
        }
        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') {
            ++c->p;
            continue;
        }
        if (*c->p == '}') {
            ++c->p;
            break;
        }
        return 0;
    }
    return 1;
}

/* `targets` 是「名字 → 字段」的对象：名字就是 §6.1 的 target 名，agent 以后只按名字找。 */
static int parse_targets(cursor* c, agent_profile* out) {
    if (!take_char(c, '{')) return 0;
    skip_ws(c);
    if (c->p < c->end && *c->p == '}') return 0; /* 空表：没有可装的东西 */

    for (;;) {
        if (out->target_count >= AGENT_PROFILE_MAX_TARGETS) return 0;
        agent_target* target = &out->targets[out->target_count];
        memset(target, 0, sizeof *target);
        if (!capture_string(c, target->name, sizeof target->name)) return 0;
        if (target->name[0] == '\0') return 0;
        if (!take_char(c, ':')) return 0;
        if (!parse_target(c, target)) return 0;
        ++out->target_count;

        skip_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') {
            ++c->p;
            continue;
        }
        if (*c->p == '}') {
            ++c->p;
            break;
        }
        return 0;
    }
    return 1;
}

static int parse_profile(const char* json, size_t len, agent_profile* out) {
    cursor scan = {json, json + len};
    if (!skip_value(&scan, 0)) return AGENT_PROFILE_ERR_JSON;
    skip_ws(&scan);
    if (scan.p != scan.end) return AGENT_PROFILE_ERR_JSON; /* 尾部还有东西 */

    cursor c = {json, json + len};
    int have_id = 0;
    int have_targets = 0;

    if (!take_char(&c, '{')) return AGENT_PROFILE_ERR_SHAPE;
    skip_ws(&c);
    if (c.p < c.end && *c.p == '}') return AGENT_PROFILE_ERR_SHAPE;

    for (;;) {
        char key[AGENT_PROFILE_KEY_MAX];
        if (!capture_string(&c, key, sizeof key)) return AGENT_PROFILE_ERR_SHAPE;
        if (!take_char(&c, ':')) return AGENT_PROFILE_ERR_SHAPE;
        if (strcmp(key, "profile_id") == 0) {
            if (!capture_string(&c, out->profile_id, sizeof out->profile_id))
                return AGENT_PROFILE_ERR_SHAPE;
            if (out->profile_id[0] == '\0') return AGENT_PROFILE_ERR_SHAPE;
            have_id = 1;
        } else if (strcmp(key, "targets") == 0) {
            if (!parse_targets(&c, out)) return AGENT_PROFILE_ERR_SHAPE;
            have_targets = 1;
        } else if (strcmp(key, "modules") == 0) {
            if (!parse_modules(&c, out)) return AGENT_PROFILE_ERR_SHAPE;
        } else if (!skip_value(&c, 1)) {
            return AGENT_PROFILE_ERR_SHAPE;
        }

        skip_ws(&c);
        if (c.p >= c.end) return AGENT_PROFILE_ERR_SHAPE;
        if (*c.p == ',') {
            ++c.p;
            continue;
        }
        if (*c.p == '}') {
            ++c.p;
            break;
        }
        return AGENT_PROFILE_ERR_SHAPE;
    }

    if (!have_id || !have_targets) return AGENT_PROFILE_ERR_SHAPE;
    return AGENT_PROFILE_OK;
}

/* ---------------------------------------------------------------- 文件读取 */

/* 整份读进堆内存（上限 PROFILE_FILE_MAX），返回的缓冲由调用方 HeapFree。
   不用栈缓冲：画像文件的大小是外部输入，栈上放它等于把上限交给对面。 */
static int read_whole_file(const char* path, char** out_text, size_t* out_len) {
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER size;
    char* text = NULL;
    if (GetFileSizeEx(file, &size) && size.QuadPart >= 0 &&
        (unsigned long long)size.QuadPart <= PROFILE_FILE_MAX) {
        HANDLE heap = GetProcessHeap();
        text = (char*)HeapAlloc(heap, 0, (SIZE_T)size.QuadPart + 1);
        if (text != NULL) {
            DWORD want = (DWORD)size.QuadPart;
            DWORD total = 0;
            while (total < want) {
                DWORD got = 0;
                if (!ReadFile(file, text + total, want - total, &got, NULL) || got == 0) break;
                total += got;
            }
            if (total == want) {
                text[total] = '\0';
            } else {
                HeapFree(heap, 0, text);
                text = NULL;
            }
        }
    }
    CloseHandle(file);

    if (text == NULL) return 0;
    *out_text = text;
    *out_len = (size_t)size.QuadPart;
    return 1;
}

/* 就地去掉首尾空白并截断：`agent.profile` 可能被手工编辑过，写了个换行也还能用。 */
static char* trim_in_place(char* text, size_t len) {
    size_t begin = 0;
    while (begin < len && is_space((unsigned char)text[begin])) ++begin;
    size_t end = len;
    while (end > begin && is_space((unsigned char)text[end - 1])) --end;
    text[end] = '\0';
    return text + begin;
}

/* 画像路径必须是绝对路径：相对的会在**游戏进程**的当前目录下解析，那与本进程的不是一个地方。 */
static int path_is_absolute(const char* path) {
    if (path[0] == '\\') return 1; /* 含 UNC 与 \\?\ 前缀 */
    return path[0] != '\0' && path[1] == ':';
}

/* ---------------------------------------------------------------- 对外 */

static agent_profile g_current;
static int g_state = AGENT_PROFILE_ERR_PATH; /* 还没加载过 = 没有画像 */
static int g_loaded = 0;

int agent_profile_load(const char* marker_path) {
    g_loaded = 0;
    g_state = AGENT_PROFILE_ERR_PATH;
    if (marker_path == NULL || marker_path[0] == '\0') return g_state;

    char* marker = NULL;
    size_t marker_len = 0;
    if (!read_whole_file(marker_path, &marker, &marker_len)) return g_state;

    HANDLE heap = GetProcessHeap();
    char* profile_path = trim_in_place(marker, marker_len);
    if (profile_path[0] == '\0' || !path_is_absolute(profile_path)) {
        HeapFree(heap, 0, marker);
        return g_state;
    }

    int rc = AGENT_PROFILE_ERR_READ;
    char* text = NULL;
    size_t len = 0;
    if (read_whole_file(profile_path, &text, &len)) {
        memset(&g_current, 0, sizeof g_current);
        rc = parse_profile(text, len, &g_current);
        HeapFree(heap, 0, text);
    }
    HeapFree(heap, 0, marker);

    if (rc == AGENT_PROFILE_OK) g_loaded = 1;
    g_state = rc;
    return rc;
}

int agent_profile_state(void) { return g_state; }

const agent_profile* agent_profile_current(void) { return g_loaded ? &g_current : NULL; }

const char* agent_profile_reason(int code) {
    switch (code) {
    case AGENT_PROFILE_OK: return "ok";
    case AGENT_PROFILE_ERR_PATH: return "path";
    case AGENT_PROFILE_ERR_READ: return "read";
    case AGENT_PROFILE_ERR_JSON: return "json";
    case AGENT_PROFILE_ERR_SHAPE: return "shape";
    default: return "unknown";
    }
}
