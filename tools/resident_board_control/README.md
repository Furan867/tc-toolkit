# SDK 私有实机测试

`benchmark.py` 用 tc-modloader 的 `tc.simulation` V2 在真实游戏中运行、暂停和复位，不发送按键，也不调用 `simctl`。每轮使用新进程、独立桌面、游戏副本和存档副本；只在这个进程设 `TC_COMPILE_INI`。不会改 Steam 安装、原存档或仓库 `opt.ini`。适用 Turing Complete 2.1.334 / Steam build 25294874 和 SDK `tc-modloader@fd494ab`。

## 构建

用 Windows Python（`py -3 -m pip install pywin32 cramjam`）和项目的 MinGW/LLVM 工具链。从 [tc-modloader 的固定提交 `fd494ab`](https://github.com/StarlyArtf/tc-modloader/tree/fd494ab6a0b58ec30afd7c6575e3b1086d7f2531) 构建 `tc-loader.dll`、`tcmod-cli.exe`：在 SDK 隔离源码目录运行 `build.ps1`，将 `TC_MINGW_BIN` 指到本机 w64devkit 的 `bin`。下文 `$SDK` 是该源码目录，`$GAME` 指向含**原厂** `compile.dll` 和 `game_engine.dll` 的游戏目录，只读；Steam 已安装转发层时，用保留原厂 DLL 的独立副本。

```bash
cmake -S native -B tmp/sdk-bench/native -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=../cmake/toolchain-mingw-w64devkit.cmake \
  -DTC_MODLOADER_SOURCE="$(cygpath -am "$SDK")"
cmake --build tmp/sdk-bench/native --target tc_sdk_bench
py -3 -X utf8 -B simplexc/tools/build.py hook
```

把下面内容存为 `tmp/sdk-bench/ref.json`。路径相对于 JSON 所在目录。候选配置复制为 `ours.json`，将 `compiler` 改成 `ours`，可加 `"options": {"host_bmi_codegen": "on"}` 等本次要测的编译开关。比较某个优化时，A、B 都用 `ours`，只改要测的开关；`ref` 是原厂基线。两臂可指向不同构建的 DLL，均须支持 `TC_COMPILE_INI`，不能用旧版 DLL 替代。

```json
{
  "dll": "../../simplexc/build/compile_hook.dll",
  "stdlib": "../../simplexc/corpus/stdlib_prefix.si",
  "llvm": "../../simplexc/build/LLVM-C.dll",
  "compiler": "ref"
}
```

## 生成、取证和测量

下列流程不依赖任何旧实验目录或玩家档。生成器输出一张无外部输入、含 48 个自由计数器的 Sandbox。`capture` 用原厂编译器保存新板的 SI 与实际 JIT，不给跑分。核对板身份（示例中 `get_component_count() = 48`）后，把 SI 明确选为后续测试的 `expected.si`。已有独立的预期 SI 时跳过 `capture`。

```bash
work=tmp/sdk-bench
py -3 -X utf8 -B tools/resident_board_control/counter_fixture.py "$work/counter"
bench=tools/resident_board_control/benchmark.py
common=(--game "$GAME" --loader "$SDK/dist" --native "$work/native" --case "$work/counter/case.json")
py -3 -X utf8 -B "$bench" capture "${common[@]}" --a "$work/ref.json" --output "$work/capture-01"
grep -F 'get_component_count() Int { return 48 }' "$work/capture-01/01-A/board.si"
cp "$work/capture-01/01-A/board.si" "$work/counter/expected.si"
py -3 -X utf8 -B "$bench" run "${common[@]}" --a "$work/ref.json" --b "$work/ours.json" \
  --blocks 2 --output "$work/ab-01"
py -3 -X utf8 -B "$bench" audit "$work/ab-01"
```

不传 `--b` 只跑一轮；传同一份 A、B 可先量 A/A 抖动。两个区块为 `ABBA`、`BAAB`，中间任何一轮失败都停止，不补挑成绩。每轮保留编译清单、JIT 字节、SDK 控制回执和逐秒样本。`audit` 重新配对实际装载和同次编译，重算 `(末拍−首拍)/经过时间`，再算每对的 B/A；游戏显示主频只用于交叉核对。场景事件到了但没有匹配的 JIT，或板没持续工作，都不算成功。测吞吐不等于语义等价验收。

自己的电路用同样的 `case.json`：`profile` 指向隔离的存档素材目录，把目标板及其同目录文件放在 `schematics/architecture/Default/`，保留需要的 `schematics/foundry/` 依赖、`settings.txt` 等；`expected_source` 指向另存的预期 SI。带程序的板应填写 `ram_ids`，并在 `program` 填 `ram_id`、`pc_offset`、`instruction_offset`、`pc_mask`、`pc_scale`：两个偏移是同板仿真状态中的 PC 和取指缓存，ROM 字节地址是 `(PC * pc_scale) & pc_mask`。工具核对 RAM 镜像、多个实际取指地址和复位；只有填了 `program` 才可用 `allow_initial_state_variation: true` 放宽未绑定状态的跨轮摘要，仍须比对初始 PC、指令和 RAM。输出包含私有源码、ROM 和电路，不要直接发布。

## 常驻控制回归

`playtest.py` 用 Turing Complete 2.1.334（Steam build 25294874）检验开板、仿真控制及同进程切板。SDK 来源是 `tc-modloader@fd494ab`。游戏在未切换到前台的私有 Windows 桌面运行，存档使用临时目录。验证保留 SDK 日志、按请求统计的编译与 JIT 记录、源码和产物原始字节。

沿用上面的 SDK 和原生构建。`FIXTURE` 指向本机既有的 `tmp/route-validation/live`，这条特定回归的测试板和 SI 固定，不接受任意电路。

```bash
py -3 -X utf8 -B tools/resident_board_control/playtest.py --controls-only \
  --game "$GAME" --loader "$SDK/dist" \
  --recorder "$work/native/tc_bench_probe.dll" \
  --driver "$work/native/tc_resident_board_driver.dll" --enter-board "$work/native/tc_enter_board.dll" \
  --board "$FIXTURE/fixture/home-small/AppData/Roaming/Turing Complete/schematics/architecture/Default/circuit.data" \
  --source "$FIXTURE/fixture/capture.graph-small/source_02.si" \
  --output "$work/controls-01"
```

实机入口共用独占控制锁 `%TEMP%/tc-aa-e153ded0/controller.lock`；每次用新的 `--output` 目录。`--controls-only` 校验初次开板、`tc.simulation` V2 运行推进、暂停稳定和复位。默认模式继续用 SDK 的 `level.load` 依次请求 AND Gate、Sandbox。每次报告关卡名和 Board 代际，另记录新编译与 JIT 装载。

`no-jit-load-observed` 表示给定观察窗口里未采到该请求的 JIT 装载，默认模式返回非零。仅在捕获到新 JIT 装载、与既有编译字节和入口唯一配对、且观察区间没有新的编译调用时，才报告 `reused-observed-output`。
