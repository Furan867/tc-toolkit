# inline hook 机制库：`native_hook` 的**唯一**定义处（docs/specs/2026-11-08-game-hook-control-infrastructure.md §4）。
#
# `hook.c` 与 `ring.c` 同库：ring 是 detour 的落点（回调只写环、不分配），两者的消费者永远是同一个壳。
# 与 `native/forward/CMakeLists.txt` 一样不写 `project()` / 目录级 `set()` —— 只设 target 属性。
# OBJECT 而不是 STATIC：`tc_facility` 用 `$<TARGET_OBJECTS:>` 把机制汇进同一份 `.a`，产品手敲
# `gcc ... -ltc_facility` 才自足（CMake 的 `PUBLIC` 传递在命令行上不存在）。
# 没有外部字节契约要保：`native_hook` 的消费者全在 native/ 内（tc_agent 经 tc_facility、tc_hook_test、
# tc_ring_test），OBJECT 库经 `target_link_libraries` 链进 target 时对象照样进产物，它们都不用改。
add_library(native_hook OBJECT hook.c ring.c)

target_include_directories(native_hook PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

set_target_properties(native_hook PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF)

target_compile_options(native_hook PRIVATE -Wall -Werror)
