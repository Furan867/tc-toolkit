# tc-toolkit

《Turing Complete》的替代编译器和仿真性能分析工具。不修改游戏 EXE，可恢复原版编译器。已在 Steam build `25294874` 验证 `host-bmi` 配置；[SI 重发](native/si/README.md)仍是离线实验。

## 运行

依赖：Windows x64、MinGW-w64 GCC 14+（`g++` / `gcc`）、CMake 3.21+、Ninja、Python 3.13+。

### 准备 LLVM

已有 LLVM 就直接用，找不到时用 `TC_LLVM_DIR` 指定安装目录。没有则运行 `python simplexc/tools/fetch_llvm.py`。见[镜像包、离线导入和解包要求](simplexc/README.md#llvm)。

### 一键编译并部署到游戏

**部署和恢复前先退出游戏。** 取好 LLVM 后，从仓库根执行：

```sh
python tools/perf_opt/cli.py build-deploy
```

恢复原版 `compile.dll`：

```sh
python tools/perf_opt/cli.py restore
```

先用原厂编译器进入主菜单，再按 [Steam 部署与配置指南](tools/perf_opt/README.md)切换到 `host-bmi`。

## Linux 原生版

支持直接为 Linux 原生版《Turing Complete》（`libcompile.so`）编译并部署 `simplexc` 优化编译器：

```sh
./simplexc/tools/build_linux.sh
./simplexc/tools/deploy_linux.sh deploy
```

详见 [Linux 原生版构建与部署指南](docs/linux.md)。

## 开发与测量

[编译器构建与测试](simplexc/README.md) · [SDK 实机基准](tools/resident_board_control/README.md) · [离线 CPU 回放](simplexc/tools/bench_cpu_replay.md) · [项目进度](docs/status.md) · [目录索引](docs/map.md)

## 许可

[MIT](LICENSE)

第三方依赖及其许可证见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
