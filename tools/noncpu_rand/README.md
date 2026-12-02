# rand-1 Sandbox 信号绑定与测量

当前实机入口为 `--phase-check --measure`。它用同请求 SI 定位反馈提交和输出缓存，显式刷新后核对线值。已完成的 45 秒实机轮受 10 kHz 配置限制。`--phase-check --measure --uncapped` 已通过暂存检查。完整结果、构建和私有复跑命令见[相位与测量记录](../../tmp/shared-run/high-concurrency/noncpu-live/phase-check/README.md)。

`ref-01` 离线复验通过了 PID 39816 的首次 Sandbox 编译与实际 JIT 字节配对，入口为 8495，SI 的 16 个永久 ID 和类别均匹配。该轮只留下聚合绑定错误，`board.json` 缺失。Loader 日志记录了板句柄在进入板场景时保留。`tc-modloader@fd494ab` 的 `docs/sdk/services.md`「Board V3」记录首开对象序列含 `kind == 0` 槽，因此旧观察器比较原始枚举长度和 16 个活元件会拒绝这种正常截面。该轮的实际枚举计数和逐通道返回值仍待实机复采。

修订版通过 Board V4 同帧查询容量、枚举和逐项读取。信号按下表的永久 ID 定位源输出和目的输入，再从当前端点连通网选择一个 SDK 32 位通道。同网的可用线段须指向同一状态槽，两路信号各自占用的四字节区间须分离。Python 使用固定存档的元件身份、位置、旋转及逐引脚驱动关系验收整个板，允许同一连通网的线段拆分或合并，以及无元件连接的线段。

| 信号 | 源永久 ID | 目的永久 ID |
|---|---:|---:|
| `visible` | 3286169363755268593 | 7803192818612041812 |
| `feedback` | 9022927090261873604 | 5822704299877752880 |

`binding.json` 记录 `get_current`、两次 `capture_objects`、`read_component`、逐条 `read_wire`、`state_size` 和逐信号候选 `from_wire`。快照含帧号、对象代际以及计数和实际写入数量。`capture_objects_count.status == -7` 是非空板的正常容量回执。候选中的 `status == -4` 表示 SDK 没有状态槽，`status == 0` 时仍核对位宽、记录身份和缓冲区范围。绑定失败时观察器给出对应阶段。正式短验收按固定 `expected.json` 核对 0、1、2、3 拍及复位，暂停输出则使用独立 `rand_oracle.py`。两个预言均以夹具摘要固定。

## 离线复跑

从 Git Bash 运行。`revision2` 保存了本次可复跑源码、DLL 和验证日志。若从提交构建，令 `native_src` 指向该工作树的 `native/bench/noncpu_rand`，`tools_src` 指向 `tools/noncpu_rand`。

```bash
main='D:/home/code-proj/Agent/proj/tc/tc-toolkit'
sdk='D:/home/code-proj/Agent/proj/tc/repos/tc-modloader'
shared="$main/tmp/shared-run"
fixture="$shared/high-concurrency/noncpu"
delivery="$shared/high-concurrency/noncpu-live"
revision="$delivery/revision2"
native_src="$revision"
tools_src="$revision"

build="$(mktemp -d)"
g++ -std=c++23 -O2 -Wall -Wextra -Werror -static -shared -I "$sdk/sdk" \
  "$native_src/observe.cc" "$native_src/board_bind.cc" -o "$build/observe.dll"
g++ -std=c++23 -O2 -Wall -Wextra -Werror -static -I "$sdk/sdk" \
  "$native_src/test_board_bind.cc" "$native_src/board_bind.cc" \
  -o "$build/test_board_bind.exe"
"$build/test_board_bind.exe"
TC_NONCPU_FIXTURE="$fixture" python -B -X utf8 "$tools_src/test_rand_live.py" -v
python -B -X utf8 "$tools_src/evidence.py" --fixture "$fixture" preflight
python -B -X utf8 -c 'import json,sys; from pathlib import Path; sys.path.insert(0,sys.argv[1]); import evidence; components,_,_=evidence.load_fixture(Path(sys.argv[2])); print(json.dumps(evidence.inspect_first_visit(Path(sys.argv[3]),components),indent=2))' \
  "$tools_src" "$fixture" "$delivery/ref-01"
```

C++ 截面模拟公开服务表，包括容量回执、占位元件、拆分导线、同槽多线段、不可用槽、错误位宽、错身份、重叠槽和断开的反馈输入。Python 使用完整固定拓扑，并核查首拍输出、复位和计时器材的原有反例。`mock-binding.jsonl` 中的值全部来自模拟服务。

## 已授权实机轮的入口

`--stage-only` 可用下方 `common` 参数核对包和存档。正式短轮由本机控制权持有者提供新输出路径及新的 `rand-1-no-key` 授予文件。使用普通参考编译器及本次构建的观察器。

```bash
route="$main/tmp/route-validation/live"
resident="$shared/resident-board-control/recovered-tool/tools/resident_board_control/playtest.py"
common=(
  --repo "$main" --resident "$resident" --fixture "$fixture"
  --game "$route/boot/game" --loader "$delivery/bin"
  --recorder "$delivery/bin/tc_bench_probe.dll" --driver "$delivery/bin/driver.dll"
  --enter-board "$delivery/bin/enter-board.dll" --observer "$revision/observe.dll"
  --control-board "$route/fixture/home-small/AppData/Roaming/Turing Complete/schematics/architecture/Default/circuit.data"
)
python -B -X utf8 "$tools_src/run.py" "${common[@]}" \
  --output "$revision/stage-review" --stage-only
python -B -X utf8 -u "$tools_src/run.py" "${common[@]}" \
  --output "$revision/ref-02" --grant "$revision/grant-ref-02.json"
python -B -X utf8 "$tools_src/evidence.py" --fixture "$fixture" inspect \
  --run "$revision/ref-02"
```

上述命令复核 `revision2` 的原始信号绑定诊断。当前实机命令与全速验证入口见页首。
