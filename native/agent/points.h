/* 点表的 C 形状。points_gen.c 与 thunks_gen.c 由 tools/gen_points.py 生成，不要手改；两个必须
   同一次生成——thunk 用 point_index 索引 k_points，错开一次就整表错位。 */
#ifndef TC_POINTS_H
#define TC_POINTS_H

#include <stdint.h>

/* 下面这段 `extern "C"` 只为一件事：`points_gen.c` / `thunks_gen.c` 是 C 生成物，本步不转语言，
   它们 include 这个头、按 C 链接找符号。设施内部其它头同样带着它，因为 C 测试也从这里进。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 签名里最多几个参数。属于点表属性，产品看不到它。 */
#define TC_MAX_ARGS 16

typedef enum {
    TC_MOD_EXE         = 1,
    TC_MOD_GAME_ENGINE = 2,
    TC_MOD_COMPILE     = 3,
} tc_module;

/* 谁接这个点：FRAME 由设施自己接管（主线程 pump 的帧来源），装 detour 前不等产品注册——所以
   别拿「有没有产品登记」去区分这两者。 */
typedef enum {
    TC_POINT_USER  = 0,
    TC_POINT_FRAME = 1,
} tc_point_kind;

/* 参数/返回值的种类。0/1/2 是 tools/gen_points.py 直接写进 points_gen.c 的值，改了就与生成物错开。 */
typedef enum {
    TC_VOID = 0,
    TC_INT  = 1,
    TC_PTR  = 2,
} tc_kind;

/* width 是参数字节数（指针恒 8）：只用于返回值取 32/64 位和 capture 拷多少，不决定寄存器分配
   （x64 每槽都是 8 字节）。 */
typedef struct {
    uint8_t argc;
    uint8_t ret;       /* tc_kind：0 = void，1 = int，2 = ptr */
    uint8_t ret_width; /* 返回值的字节数；0 = void。取 32/64 位靠它，不能一律当 32 位 */
    uint8_t kind[TC_MAX_ARGS];
    uint8_t width[TC_MAX_ARGS];
} tc_sig;

typedef struct {
    const char*    alias;
    uint8_t        module;
    uint8_t        kind; /* tc_point_kind */
    uint32_t       rva;
    const uint8_t* prologue;
    uint16_t       prologue_len;
    const tc_sig*  sig;
    /* **必须 <= 8*argc**：超了会读越 param_block 末尾（capture 侧按 min(copy_bytes, 8*argc)
       取用，别改成直接照这里拷）。 */
    uint16_t       copy_bytes;
    /* 同一个签名的多个点共用一个 thunk，所以 point_index 只能由 thunk 自己从 k_points 取回。 */
    void*          thunk;
} tc_point;

/* 构建身份：三个字段都取自 PE 头（生成器读 exe 文件，设施读同一份 exe 在进程里已映射的头，比
   的是同一件事）。Steam buildid 进程内没有来源，拿它校验等于永远通过（`probed` 恒 0），所以它
   降级成信息展示。 */
typedef struct {
    uint32_t image_size;
    uint32_t timestamp;
    uint32_t checksum;
} tc_pe_id;

extern const tc_point  k_points[];
extern const unsigned  k_points_count;
extern const uint32_t  k_points_build_id; /* 生成时的 game_build_id（Steam），仅信息展示 */
extern const tc_pe_id  k_points_pe_id;    /* 生成时的 exe 构建身份：校验用这个 */
extern const char      k_points_stamp[];  /* 生成时间与工具版本，排查用 */

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* TC_POINTS_H */
