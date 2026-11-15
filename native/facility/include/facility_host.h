/* 宿主接口：**只有** loader（以及 `host.c` 那个产生导出的 TU）该看这个头。
 *
 * 与产品接口（`facility.h`）分开的理由是「一个头一个读者」：产品不启动设施 —— 启动是 loader
 * 在目标进程外发起的一次远端调用。混在一个头里时，产品侧编译期就能看见 `tc_facility_main`
 * 并随手调它，而那条路（在游戏主线程之外跑 14 步启动）没有任何产品该走。
 */
#ifndef TC_FACILITY_HOST_H
#define TC_FACILITY_HOST_H

#include "facility.h"   /* tc_facility_anchor / tc_facility_detach */

/* 入口按裸名导出：loader 用 `GetProcAddress(模块, "tc_facility_main")` 找它，不走导入库。设施内部
   转 C++ 之后这个 TU 是 C++，不给链接名就会被修饰成 `_Z16tc_facility_mainPK9tc_config`，
   loader 拿到 NULL（实测：`objdump -p` 的导出表里就是那个修饰名）。 */
#ifdef __cplusplus
extern "C" {
#endif

/* 远端调用的参数。loader 在**目标进程**里拼一份：`cfg_path` 是指向同一块远端内存里路径字符串的
   指针，两边的字段布局必须一致，所以这个结构跨进程。`flags` 现在没有定义的位，传 0。 */
typedef struct {
    const char* cfg_path;
    unsigned    flags;
} tc_config;

/* 启动结果。与 TC_ERR_* 不是一回事：那些是「产品调设施」的错误码，这些是「loader 问设施起来没有」。
   分开是因为失败原因属于不同层：PE 不匹配不可能是产品造成的。 */
typedef enum {
    TC_START_OK               = 0,
    TC_START_NO_CONFIG        = 1,  /* cfg 是 NULL */
    TC_START_ALREADY_STARTED  = 2,  /* 这个 dll 实例里已经起过 */
    TC_START_BUILD_MISMATCH   = 3,  /* PE 三元组不等：不是同一份 exe，整批不装 */
    TC_START_IPC              = 4,  /* 管道建不出来；一个 hook 都没装 */
    TC_START_PRODUCTS         = 5,  /* 产品表读不出来 */
    TC_START_BREADCRUMB       = 6,  /* 面包屑写不出来（Win32 错误码在 GetLastError） */
} tc_start_result;

__declspec(dllexport) int tc_facility_main(const tc_config* cfg);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TC_FACILITY_HOST_H */
