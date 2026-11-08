# 转发机制库：`native_forward` 的**唯一**定义处（docs/specs/2026-11-08-game-hook-control-infrastructure.md §4）。
#
# 为什么没有 `project()`、没有目录级 `set()` / `add_compile_options()`：本文件被两个 configure 各引入一次
# （`native/CMakeLists.txt` 与 `simplexc/CMakeLists.txt`），目录级设置会顺势改掉引入方的全局状态。
# 只设 target 属性，选项挂在 target 上。
add_library(native_forward STATIC forward.c)

# PUBLIC：`native/forward/forward.h` 是壳的接口（compile 壳与 agent 都 include 它），include 路径跟着库走。
target_include_directories(native_forward PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

set_target_properties(native_forward PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF)

target_compile_options(native_forward PRIVATE -Wall -Werror)
