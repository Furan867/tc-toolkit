# 常驻私有会话验证

`playtest.py` 用 Turing Complete 2.1.334（Steam build 25294874）检验开板、仿真控制及同进程切板。SDK 来源是 `tc-modloader@fd494ab`。游戏在未切换到前台的私有 Windows 桌面运行，存档使用临时目录。验证保留 SDK 日志、按请求统计的编译与 JIT 记录、源码和产物原始字节。

## 构建和运行

Windows Python 需要 `pywin32`。从工具集根目录运行，先将 SDK 源码复制到隔离构建目录，并用其 `build.ps1` 构建 `dist/tc-loader.dll` 与 `dist/tcmod-cli.exe`。`FIXTURE` 指向本机既有私有验收目录 `tmp/route-validation/live`，包含固定版游戏、Sandbox 夹具及期望 SI。令 `CONTROL` 指向独占构建和输出目录。

```bash
cmake -S native -B "$CONTROL/native" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-mingw-w64devkit.cmake
cmake --build "$CONTROL/native" --target tc_bench_probe

g++ -std=c++23 -O2 -Wall -Wextra -Werror -static -shared \
  -I "$SDK/sdk" native/bench/resident_board_driver.cc -o "$CONTROL/driver.dll"
g++ -std=c++17 -O2 -Wall -Wextra -Werror -static -shared \
  "$SDK/tests/enter-board.cpp" -o "$CONTROL/enter-board.dll"

python -X utf8 -B tools/resident_board_control/playtest.py --controls-only \
  --game "$FIXTURE/boot/game" --loader "$SDK/dist" \
  --recorder "$CONTROL/native/tc_bench_probe.dll" \
  --driver "$CONTROL/driver.dll" --enter-board "$CONTROL/enter-board.dll" \
  --board "$FIXTURE/fixture/home-small/AppData/Roaming/Turing Complete/schematics/architecture/Default/circuit.data" \
  --source "$FIXTURE/fixture/capture.graph-small/source_02.si" \
  --output "$CONTROL/controls-01"
```

实机运行需要共享的独占控制锁 `%TEMP%/tc-aa-e153ded0/controller.lock` 及其现有父目录。每次用新的 `--output` 目录。`--controls-only` 校验初次开板、`tc.simulation` V2 运行推进、暂停稳定和复位。默认模式继续用 SDK 的 `level.load` 依次请求 AND Gate、Sandbox。每次报告关卡名和 Board 代际，另记录新编译与 JIT 装载。

`no-jit-load-observed` 表示给定观察窗口里未采到该请求的 JIT 装载，默认模式返回非零。仅在捕获到新 JIT 装载、与既有编译字节和入口唯一配对、且观察区间没有新的编译调用时，才报告 `reused-observed-output`。
