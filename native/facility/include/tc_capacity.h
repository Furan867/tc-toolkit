/* 设施内部四张定长表的容量：唯一拼写处。
 *
 * 为什么单独一个头：这四处分属四个组（`attach/points.h` 的签名槽数、`core/core_point.hh` 的点表、
 * `core/core_product.hh` 的产品表、`core/core_runtime.hh` 的在途计数），但它们是同一类东西 ——
 * 静态数组的上限。分散定义时改一处就漏一处，而漏掉的那处不报错，只在表满时才表现成「莫名失败」。
 *
 * 放在 `include/` 是因为依赖图里它是根：`attach/` `core/` 都能 include 它，反过来不行。
 * `facility.h` 也 include 它（`TC_MAX_POINTS` 是产品侧 thunk 槽表的大小）。
 */
#ifndef TC_CAPACITY_H
#define TC_CAPACITY_H

/* 点表容量，也是产品侧 thunk 槽表的大小（`facility.hh`）—— 槽表必须开在这个数上：一条 claim
   占一个槽，而 claim 的天花板就是点表能装多少点。 */
#define TC_MAX_POINTS 64

/* 产品表容量。超过就启动失败（`TC_START_PRODUCTS`），不截断。 */
#define TC_MAX_PRODUCTS 8

/* 每产品在途计数的槽位数。负数 owner（`TC_OWNER_FACILITY` 等）进来要当越界忽略，
   不能拿它索引。 */
#define PRODUCT_BUSY_SLOTS 8u

/* 签名里最多几个参数（`tc_sig.kind` / `width` 的数组长度）。属于点表属性，产品看不到它。 */
#define TC_MAX_ARGS 16

#endif /* TC_CAPACITY_H */
