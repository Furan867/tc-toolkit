/* tc_agent 这个 dll 的宿主 TU：静态库不会改导出表，所以 dll 的导出必须由一个自己编译的 TU
 * 产生（`facility_host.h` 里 `tc_facility_main` 上带了 `__declspec(dllexport)`）。
 * 引用一次入口还顺带保证链接器把库成员拉进来——否则全套设施都在 .a 里，一个都不进 dll。
 */
#include "facility_host.h"

/* `extern` 不能省：C++ 里文件作用域的 `const` 对象默认是**内部链接**，没人引用它时 `-O2` 把整个
   定义删掉 —— 连带这条「引用一次入口」失效，静态库里的 `lifecycle.cc.obj` 一个都不上链接行，
   `tc_facility_main` 就进不了导出表，loader 拿不到（实测：默认 -O0 编出来的 dll 有入口，-O2 没有）。
   给外部链接之后编译器无法假定它没人用，定义必须留着，那条引用也就留着。 */
extern void* const tc_facility_host_anchor;
void* const tc_facility_host_anchor = (void*)&tc_facility_main;
