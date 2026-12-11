# 离线 CPU 整板回放

`bench_cpu_replay.py` 接收**同一份归档 SI** 对应的原厂产物、A、B 三份已编译机器码和原始 RAM。它不启动游戏、不改造产物，也不会从 AppData 重新猜是哪张板。用于复跑编译器或 LLVM IR 实验；需要实际 JIT 采纳和真实游戏拍率时，走 [SDK 实机入口](../../tools/resident_board_control/README.md)。

用 Windows x64 Python。`--game` 指向含 `Turing Complete.exe` 与归档原厂 `compile_real.dll` 的目录（本工具只读；当前固定为 build 25294874 的原厂编译器）。仅运行自己编译或信任的机器码。每份 `.bin` 同目录配 `*.bin.entry`，带自研外部桩的产物另配 `*.bin.stubs`。

用例 JSON 的路径相对于该文件。`ram` 的键是 SI 的 `#RESET_DATA_…` / `#DATA_…` ID；指定的程序镜像必须含非零内容。`registers_id` 指向本板要验证的寄存器 RAM（取起始 256 字节），`fetch_offset` 是本板仿真状态中的 32 位取指缓存偏移。两个值是该 SI 的绑定，不是跨板的 CPU 类型常量。

```json
{
  "source": "circuit.si",
  "reference": "ref/circuit.bin",
  "ram": {"123": "rom.bin"},
  "registers_id": 456,
  "fetch_offset": 2169
}
```

```bash
py -3 -X utf8 -B simplexc/tools/bench_cpu_replay.py \
  --case "$CASE" --game "$GAME" --a "$BASELINE" --b "$CANDIDATE" \
  --cpu 15 --pairs 4 --output tmp/cpu-ab-01
```

每臂在独立宿主里从同一完整复位/活动 RAM 运行到相同语义检查点。与原厂的命令提交、仿真状态、寄存器、取指及 RAM 全部匹配后才进行 AB/BA 计时。默认热身 100 万拍，测 5000 万拍，取该次 `run` 首次读钟至完成提交后首次空闲。计时不比较插桩计数，但核两臂的首尾状态、提交和最终 RAM 一致。`plan.json`、各轮 `stdout.jsonl`、`stderr.log` 与 `result.json` 都写进新目录。`--a` 与 `--b` 指向同一产物可测 A/A；有些错误路径不会产生任何有效配对。
