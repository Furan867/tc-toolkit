# tc-toolkit

《Turing Complete》的工具集：内建编译器的开源替代（`simplexc/`）与逆向分析工具（`tools/`）。

游戏用 `compile.dll` 把 Simplex 电路源码编译成可 JIT 执行的产物。`simplexc/` 提供一个同名转发 DLL
接管这个入口，把编译请求交给自研的 Simplex → LLVM IR → x64 装配流水线；不修改游戏 EXE，随时可还原。
`tools/` 里是理解游戏二进制与运行时的分析脚本：内存扫描、符号还原、热点采样等。

## 状态

- **日常使用：** Steam build `25294874` 可通过转发层使用 simplexc；`host-bmi` 是已实测的日常配置。先用原厂编译器进入主菜单，再切换配置。见[安装、切换和恢复](tools/perf_opt/README.md)及[多电路实测](docs/notes/2026-12-02-multiboard-general-release.md)。
- **SI 生成研究：** `native/si/` 能离线重发部分 `mode_run`（每拍执行的电路代码），尚未接入日常游戏。见[离线发射和复跑](native/si/README.md)。
- **性能测量：** [SDK 私有实机基准](tools/resident_board_control/README.md)可在独立游戏和存档副本上取证、做 A/B 并离线复算；另有[离线 CPU 回放](simplexc/tools/bench_cpu_replay.md)。当前开发进度见 [docs/status.md](docs/status.md)。

## 运行

依赖：Windows x64、MinGW-w64 GCC 14+（`g++` / `gcc`）、CMake 3.21+、Ninja、Python 3.13+。

### 准备 LLVM

已有 LLVM 时不用下载：把 `TC_LLVM_DIR` 指向含 `include/llvm-c/Core.h` 和 `bin/LLVM-C.dll` 的安装根，或把完整目录放在 `simplexc/.deps/llvm`。也会查找系统 LLVM 安装；不按小版本号拒绝，构建会检查实际用到的 C API。

```sh
python simplexc/tools/fetch_llvm.py --archive "D:/Downloads/LLVM-mirror.zip"
```

本地包不联网、不用写 `--tag`；ZIP 用 Python 标准库解压。自动从上游下载用 `python simplexc/tools/fetch_llvm.py`，也可加 `--tag llvmorg-23.1.3` 复现已验版本。官方 `.tar.zst` 用 Python 3.14 自带的解码器；Python 3.13 下仅解此格式需要 `python -m pip install zstandard`。无需安装 `zstd.exe`。

### 一键编译并部署到游戏

**部署和恢复前先退出游戏。** 取好 LLVM 后，从仓库根执行：

```sh
python tools/perf_opt/cli.py build-deploy
```

恢复原版 `compile.dll`：

```sh
python tools/perf_opt/cli.py restore
```

只构建、不改游戏目录：`python simplexc/tools/build.py hook`。如果需要按清单备份和恢复，并核验游戏实际加载的 DLL，见[正式 Steam 部署指南](tools/perf_opt/README.md)。

### 跑判据（可选）

```sh
python simplexc/tools/check.py
```

六步里 `corpus`、`host_selftest`、`lower_equiv`、`hook_offline` 需要游戏目录中存在
`compile_real.dll`（部署过转发层即有；也可以手工放一份官方 DLL 的副本）。

## 切换编译器参数

正式部署先设为 `ref`；进入主菜单后按[日常切换](tools/perf_opt/README.md#日常切换)选 `host-bmi`。编译开关在下次编译生效。手动配置的键和值见 [opt.ini.example](opt.ini.example)。

## 开发

- 代码：`simplexc/`（编译器）、`native/`（转发层及原生工具）、`tools/`（分析入口）。编译器与转发层的构建入口在 `simplexc/CMakeLists.txt`，
  产物落 `simplexc/build/`。
- 文档索引：[docs/map.md](docs/map.md)。
- Simplex 的运行期语义：[docs/facts/semantics.md](docs/facts/semantics.md)。
- 官方编译器的行为（重载择优、`asm` 重新汇编、`def` 非重入……）：[docs/facts/ref-compiler.md](docs/facts/ref-compiler.md)。
- 转发层与游戏侧的契约：[docs/facts/forwarding.md](docs/facts/forwarding.md)。
- 已知的坑：[docs/pitfalls.md](docs/pitfalls.md)。

## 许可

[MIT](LICENSE)

第三方依赖及其许可证见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
