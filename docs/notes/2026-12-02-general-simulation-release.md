# 通用译码与选择网络发布 · 2026-12-02

RV32IM-11-19 使用归档程序与设备 RAM。每轮核对复位、活动 RAM、同请求 SI、CLI/DLL 产物和进程实际 JIT。仿真线程固定 P18，渲染固定 E10。每轮运行 45 秒，显示主频取 +15 至 +45 秒的 31 点中位数，实际拍率取该窗的拍数增量除以单调时钟时间。

## 实现

`selection_networks` 在 HIR 上验证驱动的互斥关系或相同载荷，合并同一选择器，并将只有一条臂读取的纯计算移入该臂。保留早读、全关、冲突和实际内存读取。入口在 `simplexc/sema/exclusive_buses.cc`。

`decoder_dispatch` 在 LLVM O2 后找出一个小整数驱动的多个相等比较，选择具有共同出口的代码区域，为已知值各生成一条路径。`clustered_decoder_dispatch` 进一步把同一输入上的重叠掩码比较按结果分组。每拍只运行命中的一份区域，未知值走默认路径。区域入口、出口、合流变量、不可复制调用和代码增长都有判据。入口在 `simplexc/codegen/decoder_dispatch.cc`。这三项均通过电路的运算和控制流识别。

## 实机成绩

| 对照批 | 有效首开 | 两臂实际 Mtick/s 中位数 | 同形状对照 |
|---|---:|---:|---|
| 原四项 → 正式七项，同一最终 DLL | 4 + 4 | **62.781 → 120.660** | 顺反序四对均提高，配对实际拍率中位 **+92.34%**，显示主频中位 62.835 → 120.736 MHz |
| 原四项 → 增加选择网络与单级分派 | 8 + 8 | 61.832 → 109.776 | 5 对全部提高，配对中位 +76.08% |
| 上述六项 → 再启用组合译码 | 5 + 5 | 109.174 → 121.470 | 4 对全部提高，增益范围 +9.62% 至 +11.26% |

对照包含各次首开的代码形状。分层以同请求基线产物的长度和入口为依据。早期校准、被拒轮次和调度较差轮次也已保留。单级分派最初的严格批因两项读数差超限，仅完成一对。各批协议及原始收据见 `tmp/sim-1947/live/final-private/README.md`。

直接对照按预先规定的 AB、BA、AB、BA 顺序配对。按出现顺序的四对中有一对代码形状相同，独立按形状重配得到两对。历史 56.171 Mtick/s 和此次同批复测的四开速度来自不同的运行窗。

## 剩余热点

七项产物的离线宿主在 1,743 个能定位的指令样本中，有 437 个（25.1%）落在时间元件、设备 RAM、屏幕槽、PC 状态及下一次取指的共同区段。单条指令的延迟尚待独立归因。显式栈相对寻址占 13.5%。原始指令表、逐窗结果和复跑命令保存在 `tmp/sim-1947/final-hotspots/README.md`。非 CPU 两板已有功能回归，全速吞吐仍待测。

## 正确性与复跑

- 三种组合的真实 RAM 至第 262144 拍和诊断 ROM 18 个逐拍提交均通过。核对 32 个寄存器、七区哈希、复位和退出。rand-1 核反馈和刷新，byte_lsr 核全部八种移位及第 2048 拍首次胜利的提交。`tmp/sim-1947/combined-screen/README.md` 给出构建、回放、宿主交叉测试与预期输出。
- `py simplexc/tools/build.py simplexc_cli objs hook codegen_selftest` 构建正式产物，`simplexc/build/codegen_selftest.exe` 核 LLVM 输入、区域入口、外部使用及不可复制调用。`py -X utf8 simplexc/tools/check_selection_networks.py --work tmp/new-selection-check` 核开关两侧各 320 次整页状态。
- 在 `tmp/sim-1947/live/final-private/` 运行 `py -3 -X utf8 -B live-four-on/audit_four_on.py --root live-decoder-direct --strata`，复算最终四项与七项的实机对照。将 `live-decoder-direct` 改为 `live-decoder-seven` 可复算六项与七项。`package-seven-on/` 保留测量产物，`source/` 保留对应版本。普通 Steam DLL 使用主工作树的配置路径。

## 日常开关与回退

在 `tc-toolkit` 根目录用 PowerShell 运行。`configure` 在下次编译生效，重新开板即可。

```powershell
py tools/perf_opt/steam_deploy.py configure clustered-selection
py tools/perf_opt/steam_deploy.py configure four
py tools/perf_opt/steam_deploy.py configure ref
```

三条分别选择发布组合、本轮前的四项组合和原厂编译器。完整还原使用本轮真实备份。

```powershell
py tools/perf_opt/steam_deploy.py close
py tools/perf_opt/steam_deploy.py restore tmp/sim-1947/steam-deployment/deployment.json
```

Steam 普通启动后，PID 33332 实载正式 DLL、原厂库和 LLVM。该进程的首个请求使用 `impl=ours`，产物和入口与七项 CLI 重编完全相同。在游戏可执行内存内读到全部 9,298 字节 `.text`，SHA-256 为 `6c6c6d98782b621f3a2d0fa155e749e1789647c300c62542b5ef30666f3054e3`。实载证据在 `tmp/sim-1947/steam-modules.log` 和 `tmp/sim-1947/steam-loaded/live.json`。`py -X utf8 tmp/sim-1947/verify_steam_request.py` 可对当前游戏编译请求重验。

Git 起点为 `baseline/simulation-20261202-1947`（`849fc1e`）。Steam 为构建 `25294874`。部署前后的摘要及原件位置在 `tmp/sim-1947/steam-deployment/deployment.json`。已安装的 `compile.dll` SHA-256 为 `278bd2bc75178aafddc1599d176f96930cde315b0503efe60dec2d25920ebcec`。
