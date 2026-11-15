/* tc_agent 这个 dll 的宿主 TU：静态库不会改导出表，所以 dll 的导出必须由一个自己编译的 TU
 * 产生（`facility_host.h` 里 `tc_facility_main` 上带了 `__declspec(dllexport)`）。
 * 引用一次入口还顺带保证链接器把库成员拉进来——否则全套设施都在 .a 里，一个都不进 dll。
 */
#include "facility_host.h"

void* const tc_facility_host_anchor = (void*)&tc_facility_main;
