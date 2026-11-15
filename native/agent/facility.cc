#include "facility.hh"

#include <array>
#include <cstddef>
#include <functional>
#include <utility>

namespace tc {
namespace {

/* 槽表：每条 claim 一个槽。thunk 是编译期生成的函数，运行期造不出来，所以只能把它们全生成出来、
   再用一张运行期的表把「下标 → handler」对上。槽的 owner 不记产品：分派时 handler 自己会从
   tc_call_product 拿到句柄，多存一份就多一处可能过期。 */
std::array<Handler, TC_MAX_POINTS> g_slots;
std::array<bool, TC_MAX_POINTS>    g_slot_used;

void dispatch_at(std::size_t index, tc_call* c)
{
    /* handler 在 claim 成功之后不会再被换掉（同一产品可能 claim 多次，槽是各自独立的），
       所以这里不需要锁；槽在 disable 后也不回收，不会有「分派到已被释放的槽」这回事。 */
    Handler& fn = g_slots[index];
    if (fn && c != NULL) fn(*c);
}

template <std::size_t I>
void thunk(tc_call* c)
{
    dispatch_at(I, c);
}

template <std::size_t... I>
constexpr std::array<void (*)(tc_call*), sizeof...(I)> make_thunks(std::index_sequence<I...>)
{
    return {{&thunk<I>...}};
}

using ThunkTable = std::array<void (*)(tc_call*), TC_MAX_POINTS>;

const ThunkTable kThunks = make_thunks(std::make_index_sequence<TC_MAX_POINTS>{});

/* post 的任务体：arg 就是那份闭包本身，跑完当场释放 —— 所有权在 tc_post 返回 0 时已移交。 */
void run_task(void* arg)
{
    std::function<void()>* fn = static_cast<std::function<void()>*>(arg);
    (*fn)();
    delete fn;
}

} // namespace

int claim_point(tc_product* me, const char* alias, tc_capability cap, Handler fn)
{
    if (!fn) return TC_ERR_ARG;

    for (std::size_t i = 0; i < TC_MAX_POINTS; ++i) {
        if (g_slot_used[i]) continue;
        g_slots[i] = std::move(fn);
        const int rc = tc_claim_point(me, alias, cap, kThunks[i]);
        if (rc != TC_ERR_NONE) {
            /* claim 失败时槽必须归还：C 侧只是拒绝了这次注册，没有人会来用这个槽。 */
            g_slots[i] = nullptr;
            return rc;
        }
        g_slot_used[i] = true;
        return TC_ERR_NONE;
    }
    /* 槽用尽。TC_ERR_QUEUE_FULL 是错误码里唯一表示「没地方放了」的那个：TC_ERR_BUSY 是并发
       冲突，TC_ERR_TAKEN 是别名被占（每个点只能一个 owner），TC_ERR_ARG 是参数写错。 */
    return TC_ERR_QUEUE_FULL;
}

int post(tc_product* me, std::function<void()> fn)
{
    if (!fn) return TC_ERR_ARG;
    std::function<void()>* heap = new std::function<void()>(std::move(fn));
    const int rc = tc_post(me, &run_task, heap);
    if (rc != TC_ERR_NONE) {
        /* 非 0 表示任务没入队，arg 的所有权没移交 —— 不在这里释放就泄漏。 */
        delete heap;
    }
    return rc;
}

} // namespace tc
