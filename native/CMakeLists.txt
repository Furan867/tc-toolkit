# native/ 的构建定义：目前只出两个骨架产物 —— tc_agent.dll（游戏进程内）与 tc_loader.exe（注入方）。
#
# 为什么单独一份而不是挂进 simplexc：`native/CMakeLists.txt` 是 native 侧目标的**唯一**定义处
# （docs/specs/2026-11-08-game-hook-control-infrastructure.md §4）；机制库本身的定义又下沉到
# `forward/CMakeLists.txt` 与 `hook/CMakeLists.txt`（各写一次，simplexc 只引入 forward），
# 本文件只负责 project() 与壳目标。
#
# 用法（在仓库根）：
#   cmake -S native -B native/build -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-mingw-w64devkit.cmake
#   cmake --build native/build
# 或 `cmake --preset mingw && cmake --build --preset mingw`（在 native/ 里跑）。
#
# 工具链是 MinGW-w64 GCC（w64devkit，从 PATH 找）—— 与 simplexc 同一份 toolchain 文件，不走 MSVC。
cmake_minimum_required(VERSION 3.21)

project(tc_native LANGUAGES C)

# C11 写死在全局：本目录没有第二套标准要照顾。`_REQUIRED ON` 让不支持的编译器在 configure 期
# 就失败，而不是悄悄退到更老的标准；`_EXTENSIONS OFF` 关掉 GNU 那套扩展。
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# `-Werror` 与 `-Wall` 一起挂：告警修干净之后它才是「下次不许新增告警」的判据 —— 骨架阶段铺好，
# 后面写 hook / IPC 时新告警当场编不过。
add_compile_options(-Wall -Werror)

# 产物落 `<构建目录>/`（约定 = native/build，见上面的用法）：Ninja 单配置默认就是这里，
# 显式写出来是因为「产物在 native/build/」是约定的一部分，不该依赖生成器默认值。
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

# ---------------------------------------------------------------- 机制库（定义在各子目录里）
# `native_forward` 只有转发机制、`native_hook` 只有 inline hook 与记录环：两个库都只含机制，
# 不含 preorder/sim_do 等业务 target 名。定义写在子目录里是因为 `simplexc/CMakeLists.txt` 也要
# 引入 `native/forward/`（编译壳复用转发机制，但不该背 hook/ring）。
add_subdirectory(forward)
add_subdirectory(hook)

# ---------------------------------------------------------------- tc_agent.dll
# 游戏进程内的 agent 壳（spec §5.3/§6）：DllMain 只保存 HINSTANCE / 关线程通知 / 清全局，
# 真正的初始化由导出的 `agent_start` 触发。
add_library(tc_agent SHARED agent/agent.c agent/ipc.c agent/capture.c agent/pump.c agent/call.c
  agent/dispatch.c agent/points_gen.c agent/thunks_gen.c agent/facility.c)
# 产物名是 tc_agent.dll（不是 libtc_agent.dll）：loader 与部署脚本按这个名字找它。
set_target_properties(tc_agent PROPERTIES
  PREFIX ""
  OUTPUT_NAME "tc_agent")
target_include_directories(tc_agent PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/agent")
target_link_libraries(tc_agent PRIVATE native_forward native_hook)

# ---------------------------------------------------------------- tc_loader.exe
# 注入方（spec §5.1）：native 侧**唯一**允许写目标进程 / 改线程上下文的地方。
add_executable(tc_loader loader/loader.c)
set_target_properties(tc_loader PROPERTIES OUTPUT_NAME "tc_loader")

# ---------------------------------------------------------------- 测试目标（不装/不发布）
# 只用于 loader 的端到端冒烟：一个空进程，活 5 秒退出。EXCLUDE_FROM_ALL：
# 默认构建不产出；测 loader 时显式 `--target tc_test_target`。
add_executable(tc_test_target WIN32 EXCLUDE_FROM_ALL tests/test_target.c)
set_target_properties(tc_test_target PROPERTIES OUTPUT_NAME "tc_test_target")

# ---------------------------------------------------------------- hook 机制离线判据
add_executable(tc_hook_test EXCLUDE_FROM_ALL tests/hook_test.c)
target_link_libraries(tc_hook_test PRIVATE native_hook)

# ---------------------------------------------------------------- ring 机制离线判据
add_executable(tc_ring_test EXCLUDE_FROM_ALL tests/ring_test.c)
target_link_libraries(tc_ring_test PRIVATE native_hook)

# ---------------------------------------------------------------- thunk 返回值掩码离线判据
# 链接 agent/ 下的真设施（dispatch + 生成物），假原函数放在测试自建的可执行页上：判据是
# 「thunk 把窄返回值的高位清掉」，不需要游戏也不需要真 hook（见 tests/thunk_abi_test.c 头部）。
# 与 probe_product 同样重编生成物而不是链 tc_agent.dll：判据要拿到 tc_dispatch_bind 与那份
# 静态状态表，链 dll 只拿得到导出符号。capture.c 得一起给 —— dispatch 无条件调它的两条记
# 录函数（没 init 时是空操作）；native_hook 是 capture 的记录环（ring.h 在 hook/ 下）。
add_executable(thunk_abi_test EXCLUDE_FROM_ALL tests/thunk_abi_test.c
  agent/dispatch.c agent/capture.c agent/points_gen.c agent/thunks_gen.c)
target_include_directories(thunk_abi_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/agent")
target_link_libraries(thunk_abi_test PRIVATE native_hook)

# ---------------------------------------------------------------- call 能力离线判据
# tc_call_new/set_int/invoke/ret/free 走的是 dispatch.c 里的那条通路，假原函数放在测试自建的
# 可执行页上：不需要游戏，也不需要真 hook（见 tests/call_api_test.c 头部）。重编生成物而不是链
# tc_agent.dll 的理由同 thunk_abi_test：判据要拿那份静态点表绑定。
add_executable(call_api_test EXCLUDE_FROM_ALL tests/call_api_test.c
  agent/dispatch.c agent/capture.c agent/points_gen.c agent/thunks_gen.c)
target_include_directories(call_api_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/agent")
target_link_libraries(call_api_test PRIVATE native_hook)

# ---------------------------------------------------------------- 产品 dll 最小验证（facility_probe）
# 一张点表 + dispatch + facility 能不能真在进程里装上一个 hook：探针走产品的路（tc_facility_start
# + tc_attach），但导出名与签名跟 tc_agent.dll 一样，于是 loader 零改动就能驱动它
# （见 tests/facility_probe.c 头部）。它重编 agent/ 下的设施源码而不是链 tc_agent.dll：两者要各持
# 一份设施静态状态，链 dll 只会拿到导出符号、拿不到 tc_facility_start。
# 进 ALL：探针本身就是判据产物，`cmake --build native/build` 之后要能直接拿它去真机跑。
add_library(probe_product SHARED tests/facility_probe.c
  agent/facility.c agent/dispatch.c agent/capture.c agent/points_gen.c agent/thunks_gen.c agent/pump.c agent/ipc.c
  agent/call.c)
set_target_properties(probe_product PROPERTIES
  PREFIX ""
  OUTPUT_NAME "probe_product")
target_include_directories(probe_product PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/agent")
target_link_libraries(probe_product PRIVATE native_forward native_hook)
