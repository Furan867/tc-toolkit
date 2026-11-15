/* 设施对自家模块（ipc.c、dispatch.c、call.c、capture.c）暴露的内部接口。
 * 产品看不到这个头 —— 产品只依赖 facility.h。放这里而不是 facility.h，是因为「列出全部产品」
 * 这种能力只该给控制面，给产品就等于开了一个绕过 owner 作用域的口子。
 */
#ifndef AGENT_FACILITY_INTERNAL_H
#define AGENT_FACILITY_INTERNAL_H

#include <stddef.h>

#include "facility.h"
#include "facility_host.h"  /* tc_config：tc_facility_config 的返回类型 */

/* 一个产品的对外快照。字段都是拷贝，调用方拿到之后产品表冻结也是安全的。 */
typedef struct {
    const char*      name;
    unsigned         needs;
    tc_product_state state;
    int              active;       /* 产品级启用位，0/1 */
    unsigned         points_owned; /* claim 的点数 */
    unsigned         points_live;  /* 其中真装上的 */
    unsigned         points_failed;
} tc_product_info;

/** @brief 产品表里几个产品。 */
unsigned tc_facility_product_count(void);

/**
 * @brief 取一个产品的快照。
 *
 * @return 0 = 成功；`TC_ERR_ARG` = index 越界或 out 为 NULL。
 */
int tc_facility_product_info(unsigned index, tc_product_info* out);

/** @brief 产品索引 → 静态令牌。越界回 NULL。
 *  @note 令牌是 `TC_PRODUCTS` 在产品的 TU 里展开的那块静态存储，永不释放；
 *        它挡住伪造指针（产品只能拿自己的）。 */
tc_product* tc_facility_product_at(unsigned index);

/** @brief 按名字找产品索引；找不到回 -1。 */
int tc_facility_product_find(const char* name);

/**
 * @brief 翻产品级 active 位（对应 `product.enable` / `product.disable`）。
 *
 * @return 0 = 成功；`TC_ERR_ARG` = 没这个产品或 active 不是 0/1；
 *         `TC_ERR_PHASE` = 设施还没到 READY；`TC_ERR_BUSY` = 刚 disable 不久、`stop` 还没跑完。
 * @note 只翻位，不 install、不碰 detour。
 */
int tc_facility_product_set_active(const char* name, int active);

/** @brief 设施走完 14 步了吗（`TC_FACILITY_READY` 之后为 1）。 */
int tc_facility_is_ready(void);

/** @brief 启动时拿到的那份 cfg 的拷贝（流程结束后仍有效）。 */
const tc_config* tc_facility_config(void);

/** @brief 一个点的对外快照，给 `points` 命令用。 */
typedef struct {
    const char*   alias;
    int           owner;    /* 产品索引 / TC_OWNER_FACILITY / TC_OWNER_NONE */
    tc_point_state state;
    tc_capability cap;
    uint64_t      hits;
} tc_point_info;

/**
 * @brief 把一条自定义 verb 请求分发给 claim 了它的产品。
 *
 * @param handled 出参：1 = 有人认领并写了 reply；0 = 没这个 verb。
 * @return 0 = 成功；`TC_ERR_ARG` = 参数不合法；`TC_ERR_QUEUE_FULL` = reply 装不下。
 * @note 回调在 IPC 线程上跑，产品自己保证线程安全。
 */
int tc_facility_verb_dispatch(const char* verb, const char* req, char* reply, size_t cap,
                              int* handled);

/**
 * @brief 直接执行某个点的原入口，把实参搬进去、返回值读回来。
 *
 * @param args  按签名逐槽填；nargs 可以比签名少（少的槽补 0），多了算 `TC_ERR_ARG`。
 * @param ret   可为 NULL。
 * @return 0 = 成功；`TC_ERR_ARG` = 越界或 nargs 超签名；`TC_ERR_NOT_CALLABLE` = 没有原入口
 *         （模块没加载 / 序言不符 / 没绑上）。
 * @note 不写 capture：call 点没有 detour，也没有 entry/exit 语义可记。
 * @warning 只能在游戏主线程调 —— 原函数碰的是关卡/仿真状态。
 */
int tc_dispatch_invoke(unsigned point_index, const uint64_t* args, unsigned nargs, uint64_t* ret);

unsigned tc_facility_point_count(void);
int      tc_facility_point_info(unsigned index, tc_point_info* out);

/**
 * @brief 推进一帧：check_pending_stops + pump + 产品 tick。
 *
 * @param now_ms 本帧时间戳（`GetTickCount64()`）。
 * @return 1 = 这一帧真推进了；0 = 同一毫秒已推进过，本次没动任何东西。
 * @note 帧点有两个（`frame.pump` 每帧都到、`frame.tick` 只在编辑器里），一次主循环可能两个都
 *       命中。没有这道守卫，同一帧会推进两遍：tick 翻倍，`stop` 的「至少晚一帧」被吃掉。
 */
int tc_facility_frame_advance(uint64_t now_ms);

/**
 * @brief 「泵会转吗」：任一帧点 LIVE 即为真。
 *
 * @param is_live 帧点 index → 是否 LIVE 的判据（生产路径传 `tc_facility_point_info` 那一档）。
 * @return 1 = 至少一个帧点 LIVE；0 = 一个都没有（含一个帧点都没装）。
 * @note 传入判据而不是直接读点状态：测试要能造出「两个帧点一个 LIVE 一个 FAILED」而不用真起设施。
 */
int tc_call_frame_ready(int (*is_live)(unsigned index));

#endif /* AGENT_FACILITY_INTERNAL_H */
