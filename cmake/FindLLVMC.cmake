# Keep headers, link input and runtime under one root; mixing installations can
# link successfully but fail when Windows loads a different LLVM-C.dll.
if(NOT LLVMC_ROOT AND LLVM_C_ROOT)
  set(LLVMC_ROOT "${LLVM_C_ROOT}")
endif()
if(NOT LLVMC_ROOT AND DEFINED ENV{TC_LLVM_DIR})
  set(LLVMC_ROOT "$ENV{TC_LLVM_DIR}")
endif()

if(LLVMC_ROOT)
  set(_llvmc_candidates "${LLVMC_ROOT}")
else()
  set(_llvmc_candidates "${CMAKE_CURRENT_LIST_DIR}/../simplexc/.deps/llvm"
                       "${CMAKE_CURRENT_LIST_DIR}/../build/llvm")
  if(DEFINED ENV{ProgramFiles})
    list(APPEND _llvmc_candidates "$ENV{ProgramFiles}/LLVM")
  endif()
  cmake_path(CONVERT "$ENV{PATH}" TO_CMAKE_PATH_LIST _llvmc_path NORMALIZE)
  foreach(_llvmc_bin IN LISTS _llvmc_path)
    if(IS_ABSOLUTE "${_llvmc_bin}" AND EXISTS "${_llvmc_bin}/LLVM-C.dll")
      get_filename_component(_llvmc_parent "${_llvmc_bin}" DIRECTORY)
      list(APPEND _llvmc_candidates "${_llvmc_parent}" "${_llvmc_bin}")
    endif()
  endforeach()
endif()

set(LLVMC_RUNTIME_DLL "")
set(LLVMC_INCLUDE_DIR "")
foreach(_llvmc_candidate IN LISTS _llvmc_candidates)
  get_filename_component(_llvmc_candidate "${_llvmc_candidate}" ABSOLUTE)
  if(NOT EXISTS "${_llvmc_candidate}/include/llvm-c/Core.h")
    continue()
  endif()
  if(EXISTS "${_llvmc_candidate}/bin/LLVM-C.dll")
    set(LLVMC_RUNTIME_DLL "${_llvmc_candidate}/bin/LLVM-C.dll")
  elseif(EXISTS "${_llvmc_candidate}/LLVM-C.dll")
    set(LLVMC_RUNTIME_DLL "${_llvmc_candidate}/LLVM-C.dll")
  else()
    continue()
  endif()
  set(LLVMC_ROOT "${_llvmc_candidate}")
  set(LLVMC_INCLUDE_DIR "${LLVMC_ROOT}/include")
  # Link the actual runtime: a leftover import library can describe exports
  # from the previous installation and hide a missing symbol until load time.
  set(LLVMC_LIBRARY "${LLVMC_RUNTIME_DLL}")
  break()
endforeach()

if(NOT LLVMC_RUNTIME_DLL OR NOT LLVMC_INCLUDE_DIR)
  message(FATAL_ERROR "找不到同一目录下的 LLVM-C 开发文件。需要 include/llvm-c/Core.h 和 bin/LLVM-C.dll（或根目录下的 LLVM-C.dll）。\n"
    "  已有解压目录：设 TC_LLVM_DIR 指向安装根；已有镜像包：python simplexc/tools/fetch_llvm.py --archive <文件.tar.zst>。\n"
    "  已检查：${_llvmc_candidates}")
endif()
message(STATUS "LLVM-C: ${LLVMC_RUNTIME_DLL}（链接：${LLVMC_LIBRARY}）")
set(LLVMC_FOUND TRUE)

add_library(LLVMC::LLVMC UNKNOWN IMPORTED)
set_target_properties(LLVMC::LLVMC PROPERTIES
  IMPORTED_LOCATION "${LLVMC_LIBRARY}"
  INTERFACE_INCLUDE_DIRECTORIES "${LLVMC_INCLUDE_DIR}"
  INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${LLVMC_INCLUDE_DIR}")
