# native/ 的构建定义：设施静态库 tc_facility、宿主 dll tc_agent.dll（游戏进程内）与 tc_loader.exe（注入方）。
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

project(tc_native LANGUAGES C CXX)

# C17 / C++23 写死在全局：本目录没有第二套标准要照顾。`_REQUIRED ON` 让不支持的编译器在 configure 期
# 就失败，而不是悄悄退到更老的标准；`_EXTENSIONS OFF` 关掉 GNU 那套扩展。
# C++ 这门语言必须现在就进 project()：语言边界（设计 §1）把产品接口与设施内部划成 C++，
# 等到第一个 .cc 出现才加会让人以为「这里只能写 C」，而那时改语言归属要连带改构建定义。
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_EXTENSIONS OFF)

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

# ---------------------------------------------------------------- tc_facility（设施静态库）
# 设施的全部实现（spec §3/§16）：产品只 include `facility.h`、只链这一份库。
# 全套都进库而不是只放 facility.c：产品链 `-ltc_facility` 就要拿到 `tc_dispatch_*` /
# `tc_capture_*` / `tc_pump_*` / `tc_ipc_*`，缺一个就是产品侧链接期未定义符号。
#
# 两个机制的**对象文件**也折进来（`$<TARGET_OBJECTS:>`）：CMake 的 `PUBLIC` 传递只在 CMake 里生效，
# 手敲 `gcc ... -ltc_facility` 的人拿不到目标图，就会撞上一堆 `forward_*` / hook 的未定义符号。
# `native_hook` 本身已经是 OBJECT（它的消费者全在 native/ 内）；`native_forward` **保持 STATIC** ——
# `simplexc` 那条链有 `compile_hook.dll` 的字节契约，对象文件一旦上链接行的对象段（`.a` 之前），
# RVA 整体位移（实测 `a5bcb159…` → `76f0ec7a…`）。所以 forward 的对象在这里另编一份。
add_library(tc_forward_objects OBJECT forward/forward.c)
target_include_directories(tc_forward_objects PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/forward")
target_compile_options(tc_forward_objects PRIVATE -Wall -Werror)

# 设施内部（设计 §1 的语言边界）全是 C++：`facility.cc` 是产品接口的 C++ 面，其余是设施本体。
# 列表里那两个 `.c` 是生成物，**有意保持 C** —— 转它们要连 `tools/gen_points.py` 的 emit 一起改，
# 那属于生成器改动，不跟这一步一起做。它们 include 的 `points.h` / `thunk_abi.h` 因此带着
# `extern "C"`，按 C 编也按 C++ 编都对得上。
add_library(tc_facility STATIC
  facility/lifecycle/lifecycle.cc facility/attach/dispatch.cc facility/capture/capture.cc
  facility/invoke/pump.cc facility/worker/worker.cc facility/control/ipc.cc
  facility/invoke/call.cc
  facility/core/core_product.cc facility/core/core_point.cc facility/core/core_runtime.cc
  facility/core/core_phase.cc
  facility/include/facility.cc
  facility/attach/points_gen.c facility/attach/thunks_gen.c
  $<TARGET_OBJECTS:native_hook> $<TARGET_OBJECTS:tc_forward_objects>)
# PUBLIC 两条 include 路径：
#   `facility/include` 是四个对外头的**裸名**入口（产品只写 `facility.h`），
#   `facility/` 是内部组的限定拼写根（`core/core_point.hh`、`attach/points.h`）——
#   带上组名是为了让 include 行自己说出跨了哪一层边界，光看文件名分不出 `points.h` 归谁。
# 机制的 include 与库同样 PUBLIC 传递 —— 产品链 `-ltc_facility` 就够，不必自己再写 hook / forward。
target_include_directories(tc_facility PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/facility/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/facility")
target_link_libraries(tc_facility PUBLIC native_hook native_forward)

# `facility/include/facility.cc` 与设施本体给产品或库带来 C++ 运行时，而它们的宿主是游戏进程：DLL 加载时要多找一个
# dll 就是多一种「部署少拷一个文件」的失败形态。静态链进去，`objdump -p` 的依赖表里就不能出现
# `libstdc++` —— 这条是判据，不只是偏好。写在 tc_facility 上是让它随 PUBLIC 传给每个产品。
target_link_options(tc_facility INTERFACE -static-libstdc++ -static-libgcc)

# ---------------------------------------------------------------- tc_agent.dll
# 游戏进程内的设施宿主 dll（spec §5.3/§6）：入口是 `tc_facility_main`，由 loader 远端调用。
# 静态库不改导出表，所以 dll 需要一个自己编译的 TU 产生导出（facility/lifecycle/host.cc）；它顺带引用一次入口，
# 保证链接器把库里的成员拉进来（否则全套设施都在 .a 里，一个都不进 dll）。那个锚点声明成
# `extern` 是必须的：C++ 里文件作用域的 `const` 默认内部链接，`-O2` 会把没人引用的定义整个删掉，
# 入口就进不了导出表（设计 §7.2）。
add_library(tc_agent SHARED facility/lifecycle/host.cc)
# 产物名是 tc_agent.dll（不是 libtc_agent.dll）：loader 与部署脚本按这个名字找它。
set_target_properties(tc_agent PROPERTIES
  PREFIX ""
  OUTPUT_NAME "tc_agent")
target_link_libraries(tc_agent PRIVATE tc_facility)

# ---------------------------------------------------------------- tc_loader.exe
# 注入方（spec §5.1）：native 侧**唯一**允许写目标进程 / 改线程上下文的地方。
add_executable(tc_loader loader/loader.c)
set_target_properties(tc_loader PROPERTIES OUTPUT_NAME "tc_loader")

# The benchmark launcher stages this target only inside a fresh private game.
add_library(tc_bench_probe SHARED EXCLUDE_FROM_ALL bench/probe.c)
set_target_properties(tc_bench_probe PROPERTIES PREFIX "")
target_include_directories(tc_bench_probe PRIVATE facility/include)
target_link_libraries(tc_bench_probe PRIVATE native_hook)
add_executable(tc_bench_payload_test EXCLUDE_FROM_ALL bench/payload_test.c)

set(TC_MODLOADER_SOURCE "" CACHE PATH "tc-modloader checkout for the SDK playtest")
if(TC_MODLOADER_SOURCE)
  add_library(tc_resident_board_driver SHARED EXCLUDE_FROM_ALL bench/resident_board_driver.cc)
  target_include_directories(tc_resident_board_driver PRIVATE "${TC_MODLOADER_SOURCE}/sdk")
  add_library(tc_enter_board SHARED EXCLUDE_FROM_ALL "${TC_MODLOADER_SOURCE}/tests/enter-board.cpp")
  foreach(target IN ITEMS tc_resident_board_driver tc_enter_board)
    target_compile_options(${target} PRIVATE -O2 -Wextra)
    target_link_options(${target} PRIVATE -static)
    set_target_properties(${target} PROPERTIES PREFIX "")
  endforeach()
  add_custom_target(tc_sdk_bench DEPENDS tc_bench_probe tc_resident_board_driver tc_enter_board)
endif()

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
# 链接设施静态库（dispatch + 生成物），假原函数放在测试自建的可执行页上：判据是
# 「thunk 把窄返回值的高位清掉」，不需要游戏也不需要真 hook（见 tests/thunk_abi_test.c 头部）。
# 链 tc_facility 而不是 tc_agent.dll：判据要拿 tc_dispatch_bind 与那份静态状态表，链 dll 只拿
# 得到导出符号。静态库给这个测试自己的那份静态状态，与 dll 互不影响。
add_executable(thunk_abi_test EXCLUDE_FROM_ALL tests/thunk_abi_test.c)
target_link_libraries(thunk_abi_test PRIVATE tc_facility)

# ---------------------------------------------------------------- call 能力离线判据
# tc_call_new/set_int/invoke/ret/free 走的是 dispatch.c 里的那条通路，假原函数放在测试自建的
# 可执行页上：不需要游戏，也不需要真 hook（见 tests/call_api_test.c 头部）。链 tc_facility 的
# 理由同 thunk_abi_test：判据要拿那份静态点表绑定。
add_executable(call_api_test EXCLUDE_FROM_ALL tests/call_api_test.c)
target_link_libraries(call_api_test PRIVATE tc_facility)

# ---------------------------------------------------------------- 外部协议层离线判据
# 进程里真起一条管道端点（`ipc_pipe_open` + `ipc_thread_start` 两段都不要求设施到 READY），
# 用同协议的客户端发 ping / status / 版本不匹配三帧。`call` 的成功那条腿要真装上的游戏函数，
# 离线到不了 —— 那是真机判据（见 tests/ipc_protocol_test.c 头部）。
add_executable(ipc_protocol_test EXCLUDE_FROM_ALL tests/ipc_protocol_test.c)
target_link_libraries(ipc_protocol_test PRIVATE tc_facility)

# ---------------------------------------------------------------- 点级停用／启用离线判据
# spec §14-4 的真机判据拿不到稳定触发源（点表里除 frame.tick 外的点全是编译路径，不改电路就不调）。
# 但那条链本身是确定性的：set_enabled(0) → bypass → 跳 handler、原实现照跑。这里直接验它。
add_executable(dispatch_disable_test EXCLUDE_FROM_ALL tests/dispatch_disable_test.c)
target_link_libraries(dispatch_disable_test PRIVATE tc_facility)

# ---------------------------------------------------------------- 两个帧点的离线判据
# `frame.pump`（主菜单与编辑器每帧都到）加进来之后的两条语义：pump_ready 判「任一帧点 LIVE」、
# 同一帧命中两个帧点时泵只推进一次。两条的分界都在设施自己身上，不看游戏；真机只能验「主菜单里
# 泵在转」，而那是 GUI 状态，进不了判据（见 tests/frame_pump_test.c 头部）。
add_executable(frame_pump_test EXCLUDE_FROM_ALL tests/frame_pump_test.c)
target_link_libraries(frame_pump_test PRIVATE tc_facility)

# ---------------------------------------------------------------- 产品 dll 最小验证（facility_probe）
# 一张点表 + facility 能不能真在进程里装上一个 hook：探针走产品的路（`TC_PRODUCTS` + `tc_claim_point`），
# 导出名 `tc_facility_main` 由设施那边给，于是 loader 零改动就能驱动它（见 tests/facility_probe.c 头部）。
# 只列探针自己的源文件、链 `-ltc_facility`：这就是产品 dll 的构建方式，多列设施源码就等于在验证
# 一种产品不会用的链接形态。
# 进 ALL：探针本身就是判据产物，`cmake --build native/build` 之后要能直接拿它去真机跑。
add_library(probe_product SHARED tests/facility_probe.c)
set_target_properties(probe_product PROPERTIES
  PREFIX ""
  OUTPUT_NAME "probe_product")
target_link_libraries(probe_product PRIVATE tc_facility)

# ---------------------------------------------------------------- 双产品验证件（§14-4/5/7/8）
# 一个 dll 两个产品：单产品验不了「disable 一个不影响另一个」与「tick 按声明序」。
# 与 probe_product 同形：只列自己的源文件 + 链 tc_facility。进 ALL，验证时直接拿它跑。
add_library(dual_product SHARED tests/dual_product.c)
set_target_properties(dual_product PROPERTIES
  PREFIX ""
  OUTPUT_NAME "dual_product")
target_link_libraries(dual_product PRIVATE tc_facility)
