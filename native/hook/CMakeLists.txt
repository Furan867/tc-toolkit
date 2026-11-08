# inline hook 机制库：`native_hook` 的**唯一**定义处（docs/specs/2026-11-08-game-hook-control-infrastructure.md §4）。
#
# `hook.c` 与 `ring.c` 同库：ring 是 detour 的落点（回调只写环、不分配），两者的消费者永远是同一个壳。
# 与 `native/forward/CMakeLists.txt` 一样不写 `project()` / 目录级 `set()` —— 只设 target 属性。
add_library(native_hook STATIC hook.c ring.c)

target_include_directories(native_hook PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

set_target_properties(native_hook PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF)

target_compile_options(native_hook PRIVATE -Wall -Werror)
