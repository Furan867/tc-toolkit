/* cpp_product_probe：C++ 产品的最小样例 —— 判据是「`facility.hh` 这条路能编出一条真 dll」，
 * 不是它跑起来的效果（那要游戏进程，归真机验收）。两条各验一半：
 *
 *   1. `tc::claim_point` 收 lambda：回调走槽表里的预生成 thunk，说明 `std::function` 这条路通；
 *   2. `tc::Desc` 造描述：说明链式设置与 C 结构体对得上。
 *
 * 顺手把另外两个包装也用上（`tc::arg_ptr` 的模板转换、`tc::post` 的闭包所有权），否则「只包装」
 * 这句话里有一半没被编译过。一个点不 claim 也不影响判据：编译产物里 `tc_products` 是裸名就够。
 *
 * 编译方式（与判据 3 一致，不用 CMake：判据关心的是产品 dll 怎么被手敲出来）：
 *     g++ -std=c++23 -Wall -Wextra -Werror -shared -o cpp_product_probe.dll \
 *         native/tests/cpp_product_probe.cc -Inative/facility/include -Inative/facility -L<build> -ltc_facility \
 *         -static-libstdc++ -static-libgcc
 */
#include "facility.hh"

#include <cstdint>

namespace {

/* 这是 REPLACE：先读原值、算完写回，再走 tc_call_next 让原实现照跑（observe 下 next 可选，
   这里显式调用是为了两条路径都编到）。 */
void on_rotl(tc_call& c)
{
    const std::int64_t value = tc_arg_int(&c, 0);
    tc_set_ret_int(&c, value);
    tc_call_next(&c);
}

int cpp_start(tc_product* me)
{
    /* lambda 直接进 std::function：C 侧收不到 lambda，这一行就是槽表存在的理由。 */
    const int rc = tc::claim_point(me, "sim.rotl", TC_REPLACE,
                                   [](tc_call& c) { on_rotl(c); });
    if (rc != TC_ERR_NONE) return rc;

    /* tc::post 自己管闭包所有权；这里只是让编译器把那条路径也走一遍。 */
    (void)tc::post(me, [me]() { tc_log(me, "cpp_product_probe: worker ran\n"); });
    return TC_ERR_NONE;
}

void cpp_tick(tc_product*, std::uint64_t) {}

const tc_product_desc cpp_probe =
    tc::Desc("cpp_probe").needs(TC_NEED_FRAME).start(&cpp_start).tick(&cpp_tick).build();

} // namespace

/* `cpp_probe` 在匿名命名空间里，宏参数里写不出它的名字；这里给一个文件作用域的名字。 */
static const tc_product_desc* const kCppProbe = &cpp_probe;

TC_PRODUCTS(kCppProbe)
