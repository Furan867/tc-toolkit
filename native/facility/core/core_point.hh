/* 点绑定表：设施自己那一份「谁认领了这个点、装上没有、跑不跑」的状态（设计 §3 的 `core/`）。
 *
 * 与 attach 层（`dispatch.cc`）的绑定表是**两张表**，别试图合并：那张表是热路径读的不可变数据
 * （sig / 下一跳 / 启用位 / 命中数），这张表只在启动期与开关时动（owner / cap / handler / detour）。
 * 合并会把 `tc_dispatch` 的读面扩到这张表上，等于让热路径去碰加锁或原子。
 *
 * **命中数不在这里**：hits 归 attach（`tc_dispatch_hits`）。放进 core 就得到 `core ↔ attach`
 * 这个新环；拼快照的活归唯一消费者 `ipc.cc`。
 */
#ifndef AGENT_CORE_POINT_H
#define AGENT_CORE_POINT_H

#include <stdint.h>

#include "facility.h" /* tc_call / tc_capability / tc_point_state */
#include "tc_capacity.h" /* TC_MAX_POINTS：点表容量 */

#ifdef __cplusplus
extern "C" {
#endif

/* 设施自己持有的点（frame.tick）用这个 owner。产品索引从 0 起，不会撞上。 */
#define TC_OWNER_FACILITY (-1)
#define TC_OWNER_NONE     (-2) /* 还没绑 */

/* detour 的句柄（`hook.h` 的正体）。这里只存指针、不碰它，所以不 include hook.h ——
   core 只该依赖对外头与点表形状，把机制头拉进来会让「core 不依赖机制」这条依赖边失效。 */
struct forward_hook;

/* 一个已认领/待认领的点。`next` 为 NULL = 这个点没装上（call 点例外：它的 next 就是原入口）。 */
typedef struct {
    void (*handler)(tc_call*);
    void*                target;
    void*                next;
    struct forward_hook* hook;
    tc_capability        cap;
    int                  owner; /* 产品索引，或 TC_OWNER_FACILITY */
    unsigned             claimed;
    unsigned             installed;
    tc_point_state       state;
} tc_core_point;

/* ------------------------------------------------------------------ 读 */

/** @brief 点槽。越界回 NULL。
 *  @note 返回可写指针：启动流程（`lifecycle.cc` 的 6~11 步）是这张表的唯一写者，它按字段推进
 *        detour 装配。只读的读者用下面那几个 getter，别从这里改。 */
tc_core_point* tc_core_point_at(unsigned index);

/** @brief 这个点算谁的（产品索引 / `TC_OWNER_FACILITY` / `TC_OWNER_NONE`）。越界回 `TC_OWNER_NONE`。 */
int tc_core_point_owner(unsigned index);

/** @brief 点状态。越界回 `TC_STATE_NONE`。
 *  @note 「泵会转吗」只看它 —— 不需要整份快照（那份快照要 attach 的 hits，会把调用层拖进环里）。 */
tc_point_state tc_core_point_state(unsigned index);

/** @brief 认领方式。越界回 0（不是三种能力里的任何一个）。 */
tc_capability tc_core_point_cap(unsigned index);

/* ------------------------------------------------------------------ 写 */
/* 只该从 `lifecycle.cc` 的启动流程调。 */

/** @brief 清空整张表：全零 + owner 标成 `TC_OWNER_NONE`（全零的 owner 是 0，会被当成 0 号产品的点）。 */
void tc_core_points_reset(void);

/** @brief 撤掉某个产品的全部认领：点表那几格归零，别的产品随后能重新 claim。
 *  @note 启动失败路径用。`stop` 不调它 —— 停用只翻启用位，认领关系留着，enable 才能原地回来。 */
void tc_core_point_release_owner(int owner);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_CORE_POINT_H */
