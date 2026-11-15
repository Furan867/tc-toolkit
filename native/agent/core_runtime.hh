/* 运行期共享量：游戏主线程 id 与每产品在途计数（设计 §3 的 `core/`）。
 *
 * 这两样是「谁在碰这个产品」的唯一事实来源：调用层（`call.cc`）靠主线程 id 决定同步执行还是投队列，
 * attach 与生命周期靠在途计数决定 `stop` 什么时候能调。
 *
 * 名字里的 `agent_pump_` 是历史包袱：调用点落在两个测试里，本步不许改判据代码，所以名字跟着
 * 状态一起搬，改名留到测试也跟着重组的时候。
 */
#ifndef AGENT_CORE_RUNTIME_H
#define AGENT_CORE_RUNTIME_H

/* 每产品在途计数的槽位数。负数 owner（`TC_OWNER_FACILITY` 等）进来要当越界忽略，
   不能拿它索引。 */
#define TC_PRODUCT_BUSY_SLOTS 8u

/* C 测试（`tests/call_api_test.c` 等）也从这里进：C++ TU 里的定义必须能被它们按裸名找到。 */
#ifdef __cplusplus
extern "C" {
#endif

/** @brief 游戏主线程的线程 id；0 = 还没取到（启动第 1 步之后才有）。 */
unsigned long agent_pump_main_tid(void);

/** @brief 记下主线程 id。帧 handler 在取不到时会补一次（`--exe` 路径注入时主窗口还没建）。 */
void agent_pump_set_main_tid(unsigned long tid);

/** @brief 在途计数 +1 / -1。每产品一个。
 *  @note 成对使用，`enter` 之后必须走到 `leave` —— `stop` 延迟就靠这个数归零。 */
void tc_product_busy_enter(unsigned product_index);
void tc_product_busy_leave(unsigned product_index);

/** @brief 这个产品当前还有几个在途。 */
unsigned tc_product_busy(unsigned product_index);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* AGENT_CORE_RUNTIME_H */
