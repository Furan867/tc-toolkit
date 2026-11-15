/* 启动相位与配置拷贝（设计 §3 的 `core/`）。
 *
 * 相位是设施里唯一一个「别的模块要问、但只由生命周期改」的量：控制面用它决定 `status` 报
 * absent 还是真实状态，产品或 verb 的调用用它挡在 READY 之前。配置那份拷贝同理 —— 入口给的
 * 指针在返回后就释放了（loader 那边），所以拷贝必须活过启动调用本身。
 */
#ifndef AGENT_CORE_PHASE_H
#define AGENT_CORE_PHASE_H

#include "facility_host.h" /* tc_config：配置拷贝的类型 */

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TC_PHASE_IDLE     = 0,
    TC_PHASE_CLAIMING = 1, /* 第 6~7 步：产品与设施都在 claim */
    TC_PHASE_FROZEN   = 2, /* 第 8 步之后：表不可变 */
    TC_PHASE_READY    = 3, /* 第 13 步之后 */
} tc_core_phase;

/** @brief 现在在哪一档。 */
tc_core_phase tc_core_phase_get(void);

/** @brief READY 了吗（控制面与调用层都问这一个，不各自比枚举）。 */
int tc_core_is_ready(void);

/** @brief 相位改到 `phase`。 */
void tc_core_phase_set(tc_core_phase phase);

/** @brief IDLE → CLAIMING 的抢占式切换，同一 dll 实例只允许成功一次。
 *  @return 1 = 抢到了；0 = 之前已经起过（调用方回 `TC_START_ALREADY_STARTED`）。 */
int tc_core_phase_try_claim_start(void);

/** @brief 启动失败：相位退回 IDLE，让下一次启动还能进。 */
void tc_core_phase_abort_start(void);

/** @brief 记下 cfg（路径做拷贝，`flags` 原样存）。
 *  @return 0 = 成功；-1 = 路径空或太长（调用方回 `TC_START_NO_CONFIG`）。 */
int tc_core_config_set(const char* cfg_path, unsigned flags);

/** @brief 启动时拿到的那份 cfg 的拷贝；还没记下来时回 NULL。
 *  @note 指针活到进程结束。 */
const tc_config* tc_core_config(void);

/** @brief 配置目录（日志与记录落盘要拼路径）。还没记下来时回 NULL。
 *  @note 与 `tc_core_config()->cfg_path` 同一个字符串，但能直接拼路径、不必先查 NULL。 */
const char* tc_core_config_path(void);

/** @brief 管道建起来了吗。needs 判据（`TC_NEED_IPC`）读它。 */
int tc_core_ipc_up(void);

void tc_core_set_ipc_up(int up);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* AGENT_CORE_PHASE_H */
