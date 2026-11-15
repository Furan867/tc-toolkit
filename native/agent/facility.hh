/* 产品接口的 C++ 面：**只包装 `facility.h`，不新增能力，不碰 C 核心**。四件事各解决一处摩擦，
   哪一件都能手写成同样的 C 代码 —— 这里的价值是少写错，不是多做事。
 *
 * 产品 dll 必须带 `-static-libstdc++ -static-libgcc`：游戏进程里不该多一个 libstdc++ 依赖。 */
#ifndef TC_FACILITY_HH
#define TC_FACILITY_HH

#include "facility.h"

#include <functional>

namespace tc {

/* handler 用引用收 tc_call：C 侧传进来的指针不会是空（dispatch 只在自己伪造的栈帧上调 handler），
   而每个 handler 正文都得写 `*c` 的 `c` 要处理空值是纯噪音。 */
using Handler = std::function<void(tc_call&)>;

/* 注册一个点，handler 可以是 lambda / std::function。
 *
 * 回调本身在 C 侧是裸函数指针，运行期造不出来，所以这里用 TC_MAX_POINTS 个预生成的 thunk 组一张
 * 槽表：每条 claim 占一个槽，thunk 把自己在表里的下标交给统一分派。槽在 claim 时分配、产品
 * disable 时不回收（简单可靠）；claim 本身失败则当场归还，否则反复重试会把表耗光。
 *
 * 槽用尽返回 TC_ERR_QUEUE_FULL：`TC_ERR_*` 里只有它是「没地方放了」，而 TC_ERR_BUSY 是并发冲突、
 * TC_ERR_ARG 是调用者写错参数、TC_ERR_TAKEN 是「别名被别人占了」（同一个点只能一个 owner）。
 *
 * 只能在 start 窗口内调，语义与 tc_claim_point 一致（cap 不是 TC_CALL 时 handler 不能为空）。 */
int claim_point(tc_product* me, const char* alias, tc_capability cap, Handler fn);

/* 读第 i 个实参槽位的原值并转成 T*。槽位是原值，不跟随解引用 —— 与 tc_arg_ptr 一致。 */
template <class T>
T* arg_ptr(const tc_call* c, int i)
{
    return static_cast<T*>(tc_arg_ptr(c, i));
}

/* 投递一个闭包到 worker。内部 new 一份闭包、任务体里 delete；tc_post 返回非 0 时所有权没有
   移交，这里当场释放，所以调用方永远不必管这块内存。 */
int post(tc_product* me, std::function<void()> fn);

/* 产品描述（7 个字段）。链式设置完用 build() 拿填好的 tc_product_desc：
 *
 *     static const tc_product_desc probe =
 *         tc::Desc("probe").needs(TC_NEED_FRAME).start(&start).build();
 *
 * 不做虚函数基类：descriptor 是 C 结构体，产品表是 const 静态数组，加基类要改 C 侧。 */
class Desc {
  public:
    explicit Desc(const char* name) { d_.name = name; }

    Desc& needs(unsigned v)
    {
        d_.needs = v;
        return *this;
    }
    Desc& user(void* v)
    {
        d_.user = v;
        return *this;
    }
    Desc& start(int (*fn)(tc_product*))
    {
        d_.start = fn;
        return *this;
    }
    Desc& stop(void (*fn)(tc_product*))
    {
        d_.stop = fn;
        return *this;
    }
    Desc& tick(void (*fn)(tc_product*, uint64_t))
    {
        d_.tick = fn;
        return *this;
    }
    Desc& ready(void (*fn)(tc_product*, int))
    {
        d_.ready = fn;
        return *this;
    }

    /* 未设置的字段都是 NULL / 0：C 侧对每个回调都判空，不填就是「没有这个回调」。 */
    tc_product_desc build() const { return d_; }

  private:
    tc_product_desc d_{};
};

} // namespace tc

#endif /* TC_FACILITY_HH */
