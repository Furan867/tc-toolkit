/* 产品表与自定义 verb 表：跨模块共享的那份状态（设计 §3 的 `core/`）。
 *
 * 读者只有两种：控制面（`ipc.cc` 拼 `status`/`products`）与调用层（`call.cc` 判产品还 active 吗）。
 * 写入口只该从生命周期（`lifecycle.cc` 的 14 步启动与开关）进 —— 它是唯一知道「现在该是谁的状态」的模块。
 *
 * **聚合快照不在这里**：`tc_product_info` 那种带点计数的整条快照要 attach 的命中数/点状态，
 * 放进 core 就得到 `core ↔ attach` 这个新环。core 只给纯字段，拼快照的活归唯一消费者 `ipc.cc`。
 */
#ifndef AGENT_CORE_PRODUCT_H
#define AGENT_CORE_PRODUCT_H

#include <stddef.h>

#include "facility.h"    /* tc_product / tc_product_desc / tc_product_state */
#include "tc_capacity.h" /* TC_MAX_PRODUCTS：产品表容量 */

#ifdef __cplusplus
extern "C" {
#endif

#define TC_CORE_MAX_VERBS 8

/* ------------------------------------------------------------------ 读 */

/** @brief 产品表里几个产品。 */
unsigned tc_core_product_count(void);

/** @brief 产品索引 → 静态令牌。越界回 NULL。
 *  @note 令牌是 core 里的静态存储，永不释放；生命周期用它与产品交回来的指针比对，
 *        挡住伪造指针（产品只能拿自己的）。 */
tc_product* tc_core_product_at(unsigned index);

/** @brief 产品交回来的令牌 → 产品索引；不是本表的令牌（伪造指针 / NULL / 已越界）回 -1。
 *  @note 比对的是指针本身，所以只有本表发出去的那几格能过。生命周期拿它做 claim/post 的第一道闸。 */
int tc_core_product_index(const tc_product* token);

/** @brief 按名字找产品索引；找不到回 -1。 */
int tc_core_product_find(const char* name);

/** @brief 产品名。越界回 NULL。 */
const char* tc_core_product_name(unsigned index);

/** @brief descriptor 的 needs 位。越界回 0。 */
unsigned tc_core_product_needs(unsigned index);

/** @brief 产品 descriptor（start/stop/tick/ready 都在这上面）。越界回 NULL。 */
const tc_product_desc* tc_core_product_desc(unsigned index);

/** @brief 产品级启用位，恒 0/1。越界回 0。 */
int tc_core_product_active(unsigned index);

/** @brief 产品状态。越界回 `TC_PRODUCT_DISABLED`。 */
tc_product_state tc_core_product_state(unsigned index);

/** @brief claim 的点数。越界回 0。 */
unsigned tc_core_product_points_owned(unsigned index);

/** @brief 其中真装上的点数。越界回 0。 */
unsigned tc_core_product_points_live(unsigned index);

/** @brief 装失败的点数。越界回 0。 */
unsigned tc_core_product_points_failed(unsigned index);

/** @brief stop 的延迟档位：0 = 不欠，1 = 本帧先等着，2 = 在途归零就调 stop。越界回 0。 */
int tc_core_product_stop_pending(unsigned index);

/* ------------------------------------------------------------------ 写 */
/* 全部只该从 `lifecycle.cc` 的启动流程与 product.enable/disable 调。越界一律静默忽略：
   调用方都已经拿产品索引，越界只可能是自己的 bug，而这里没有可报的错路。 */

/** @brief 往表尾登记一个产品并分配令牌。
 *  @return 新索引；表满或 desc/name 为 NULL 回 -1。 */
int tc_core_product_add(const tc_product_desc* desc);

void tc_core_product_set_active(unsigned index, int active);
void tc_core_product_set_state(unsigned index, tc_product_state state);
void tc_core_product_set_points_owned(unsigned index, unsigned owned);
void tc_core_product_set_points_installed(unsigned index, unsigned live, unsigned failed);
void tc_core_product_set_stop_pending(unsigned index, int pending);

/* ------------------------------------------------------- 自定义 verb 表 */

typedef int (*tc_core_verb_fn)(const char* req, char* reply, size_t cap);

typedef struct {
    const char*     name;
    size_t          reply_cap;
    tc_core_verb_fn fn;
    int             owner; /* 产品索引 */
} tc_core_verb;

/** @brief 按名字找 verb；没有回 NULL。 */
const tc_core_verb* tc_core_verb_find(const char* name);

/** @brief 登记一条 verb。
 *  @return 0 = 成功；-1 = 表满或重名。
 *  @note 形状（非空名、非 NULL 回调、reply_cap > 0）由调用方先校验：这里只判表满与重名，
 *        因为这两种才是 `TC_ERR_TAKEN` 的那一档。 */
int tc_core_verb_add(int owner, const char* name, size_t reply_cap, tc_core_verb_fn fn);

/** @brief 撤掉某个产品的全部 verb（start 失败时回滚用）。 */
void tc_core_verb_drop_owner(int owner);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_CORE_PRODUCT_H */
