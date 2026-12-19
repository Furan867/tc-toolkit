# Linux 原生版构建与部署指南

本移植版让 `tc-toolkit` 的 `simplexc`（Simplex → LLVM → x86_64）编译器直接运行在 **Linux 原生版《Turing Complete》**（`Turing Complete.x86_64` + `libcompile.so`）上，无需切换到 Proton。

## 环境依赖

- Linux x86_64
- GCC / G++（支持 C++23）
- LLVM 开发库（含 `llvm-config`、`llvm-c/*.h` 和 `libLLVM` 共享库，推荐 LLVM 23+）
- Python 3

例如在 Arch Linux 上：

```sh
sudo pacman -S gcc llvm python
```

## 编译

在仓库根目录执行：

```sh
./simplexc/tools/build_linux.sh
```

产物位于 `simplexc/build/linux/libcompile.so`。如果系统中存在多个 LLVM 版本，可通过环境变量指定 `LLVM_CONFIG=llvm-config-23`。

## 部署到 Steam 原生版游戏

**部署或恢复前请先完全退出游戏。**

```sh
./simplexc/tools/deploy_linux.sh deploy
```

脚本会自动查找 Steam 原生版游戏目录（也可用 `TC_GAME_DIR=/path/to/Turing\ Complete` 手动指定）：

1. 将原版 `libcompile.so` 备份为 `libcompile_real.so`（不会覆盖已有备份）。
2. 复制新编译的 `libcompile.so` 和 `stdlib_prefix.si` 到游戏目录。
3. 若游戏目录尚无 `opt.ini`，自动生成默认开启 `host-bmi` 与 `ours_with_fallback` 的 `opt.ini`。

查看当前状态与最近编译日志：

```sh
./simplexc/tools/deploy_linux.sh status
```

恢复原版编译器：

```sh
./simplexc/tools/deploy_linux.sh restore
```

## 配置与日志

- 游戏目录里的 `opt.ini` 在**每次电路编译时重新读取**，修改后保存即可生效，无需重启游戏：
  - `compiler = ours_with_fallback`（默认）：优先走 LLVM 优化编译器，遇到未支持语法自动回退 `libcompile_real.so`。
  - `compiler = ref`：切回原版编译器，方便做主频前后对照。
  - `compiler = ours`：强制仅用自研编译器。
- 编译日志写在游戏目录的 `tc_simplexc.log`（记录 `impl=ours|fallback|ref`、源码长度、机器码长度、入口偏移及耗时）。

## 移植实现说明

- `simplexc/codegen/llvm_ffi.hh`：Linux 下切换目标三元组为 `x86_64-pc-linux-gnu` 与 ELF DataLayout。
- `simplexc/assemble/assemble.cc`：在保留 COFF 支持的基础上新增 ELF64 x86_64 目标文件解析与重定位（`.rodata`、`R_X86_64_64`、`R_X86_64_PC32`、`R_X86_64_PLT32`）。
- `simplexc/shell/entry_shim.S`、`simplexc/runtime/rt_min.cc`、`simplexc/shell/simplexc_core.cc`：Linux System V AMD64 入口桩与 POSIX 运行时映射（`pthread_exit`、`mmap`/`mprotect`/`munmap`、`clock_gettime`、`nanosleep`、`write`）。
- `native/compile/libcompile_linux.c`：导出 Linux 原生 `libcompile.so` 的全部 7 个符号（匹配 System V AMD64 下 Nim `compile(NimStr, int): CompileResult` 调用约定），转发非编译接口并处理 `opt.ini` 与回退。
