# SI 与 HIR 通用按需选型实验

2026-12-02 23:21 至次日 00:06 的时间盒，基线 `14582db` 日常 `host-bmi`。完整证据目录为 `tmp/route-2321/`。研究分支 `research/demand-route-prototypes` 保留两个可运行原型、共同夹具和后端实验工具，提交 `1d1d7aa`。日常安装沿用原发布版。下一单见[执行计划](../superpowers/plans/2026-12-03-general-demand-route.md)。

## 同一计算，两种表示

共同程序读取变化的两个 U32 输入，经过加、异或、移位和两次乘法，两个受保护的输出分别在条件 a、b 成立时使用结果。另一个版本无条件写出该结果。两层独立推出 `a || b`，需求率 1/64 的 4,096 次调用中生产者从 4,096 次降至 64 次。第三个严格读者使两层都保留全部求值，产物与各自基线相同。每臂核对 24,900 个未插桩整页结果，计数单独执行。CPU12 上交换链接布局复测，需求稀疏且连续时 SI 原型提速 1.83%–2.79%，HIR 原型下降 4.94%–5.08%。随机半数需要时，两者都明显变慢。[汇总和原始配对](../../tmp/route-2321/comparison/README.md)

独立交换结果合流的位置得到三种 `.text`。原始共同夹具与拓扑直出同为 86 字节，摘要 `13294f697381a218…`。把两个消费者都放进分支与图生成版同为 122 字节，摘要 `990eef99fb1330d4…`。只把生产者放进分支与 HIR 版同为 113 字节，摘要 `f6cbd4d2a13b6a5e…`。两种前端在此例中传递的语义足以表达两种机器结果。[编译与摘要](../../tmp/route-2321/placement/result.json)

## 整板证据

| 工作负载 | 观察与取舍 |
|---|---|
| Counter 归档 request 4 | SI 由同请求的 53 个动作构图，能把八个定义移到 Set=0 路径，383 拍和最终提交一致。原版 O2 已有跳过打包的分支。错误地读取网 295 的第一个累积版本，会把预期 65 写成 193。另一故障注入使首次应停的第 1 拍拖到第 382 拍。[拓扑与 HIR 对照](../../tmp/route-2321/paired-board/README.md) |
| rand-1、byte_lsr | 最终 O2 同块筛查均为零个可排程的多读者区域。版本化 HIR 在 byte_lsr 发现八个有条件的算术定义，其中有些已被 O2 放到选中臂。rand-1 的旧状态还供缓存和刷新使用。[版本分析](../../tmp/route-2321/versions/README.md) |
| 手动 RV32 非 CSR | 在 5,000 万实际程序拍上，逐值理想观察为每拍 80.47/313.43 个 O2 操作可省。这个数忽略守卫成本且含晚到条件。可排程的九组分别只有 1–8 个操作。最大的乘积区域 99.977% 的拍能跳过，整板未插桩的 16 对却为 −0.45%。[完整测量边界](../../tmp/route-2321/opportunity/README.md) |
| 同板、另一条预先固定的规则 | 对已有同一谓词控制的四个选择做分派。共享区域相对生产版 16 对中位 +3.88%，逐生产者版本相对生产版八对 +4.01%，两者直接比较仅 +0.10%。所有臂核相同程序、设备 RAM 和提交指纹。[三臂计时](../../tmp/route-2321/region-cost/README.md) |
| Win95、手动 +CSR、TCMIPS PAL | 本轮冻结的前端 HIR 原型在三板及四个新种子合成图上均与基线机器码全等。冻结的后端区域规则在 Win95 与 CSR 的真实 RAM 回放相对生产基线分别 +7.54%、+1.19%（各八对）。共享区域相对逐生产者分别 +2.17%、−1.13%。PAL 命中，但原 IR 往返的 blob、入口、桩表都变了，计时资格拒收。三张 CPU 是本轮留出，上轮曾用于评测。[前端结果](../../tmp/route-2321/blind/README.md) · [后端结果](../../tmp/route-2321/region-blind/README.md) |

在 rand-1 的真实 burst 外壳内加入合成双采样保持网络，CPU4 两批各八对，完整区域的离线 SI 投影为 +5.56%、+4.55%，归一化输入上的 HIR 为 +3.54%、+4.14%。仅移动末端 XOR 则下降 6.89%、7.68%。同一新存档已制成 v16 `circuit.data`。私有游戏进入 Sandbox 后未取得本次电路的编译/JIT 配对，故这组速度只计离线投影。[合成板测试](../../tmp/route-2321/burst-witness/README.md) · [开板记录](../../tmp/route-2321/game-capture/README.md)

## 自行复跑

在研究分支已构建的隔离工作树执行，`main` 指向有归档和原基线编译器的工具树。第一个命令包含所有守卫组合、严格读者、错误路径、机器乘法计数和整页校验。第二个命令重建手动板后端三臂，结果可与 `region-cost/manual/` 同名 IR 逐字节比较。全部命令只写本地新目录。

```bash
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
bash native/si/check_demand_region.sh "$main" tools/demand_route tmp/recheck-si
python -X utf8 tools/demand_route/region_pilot.py "$main/tmp/route-2321/opportunity/manual" tmp/recheck-region
python -X utf8 simplexc/tools/test_check_guarded_cones.py
```

HIR 的整页、拒绝和机器路径复跑命令见 `tmp/route-2321/hir/README.md`。真实拓扑区域复跑见研究分支 `docs/notes/2026-12-02-si-demand-union.md`。跨拍缓存的独立筛查详见 `tmp/route-2321/temporal/README.md`。
