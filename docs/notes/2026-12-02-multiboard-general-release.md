# 多电路通用优化实测 · 2026-12-02 22:07–22:52

日常 Steam 档 `host-bmi` 在原七项上按当前处理器实际支持的 BMI1/BMI2 指令集生成机器码。收益集中于可用较少指令完成的位运算和变长移位。另一项 `recover_bit_lanes` 在一个基本块内跟踪每个结果位来自哪个输入位、经过哪些布尔运算，在有净指令节省时恢复整字操作。`general` 同时开启两项。根据留出电路中可重复的退化，日常档只开 BMI。基线 `baseline/general-2207` 为 `7433192`，开发依据为通用算子、合成电路和非 CPU 语料，四份用户 SI 保留到候选实现冻结后测试。

## 实际游戏

下表为每臂实际拍率中位数，单位为百万拍/秒，增益单独按配对计算。私有游戏核对了同请求 SI、JIT 采纳、时钟、实际拍数、活动状态和复位。

| 电路 | 新增选项 | 七项基线 | 候选 | 配对增益中位数 |
|---|---|---:|---:|---:|
| 手动 RV32 | 日常 BMI | 71.843 | 74.424 | +3.74% |
| rand-1 | BMI | 648.741 | 647.002 | −0.26% |
| 并行反馈 | BMI | 543.924 | 542.591 | −0.24% |
| Counter lanes | 两项 | 90.728 | 91.526 | +0.88% |
| rand-1 | 两项 | 654.288 | 650.651 | −0.73% |
| 并行反馈 | 两项 | 543.444 | 541.076 | −0.60% |

手动 RV32 四对均提高，范围 +2.95% 至 +4.61%。原配程序镜像为 85,052 字节，多组直接 PC 与取指值吻合。首批的完整初始状态摘要有差异，第二批初态摘要一致，配对中位 +3.98%。Win95、PAL 首开未核到匹配 JIT，CSR 首开元件数不符，仅保留回放成绩。实机拒收及复跑见 `tmp/general-2207/live/README.md`，八轮日常档收据见 `daily-bmi-audit.json`。

## 留出回放

每项八对交替执行，CPU15，真实复位与活动 RAM、寄存器及程序取指经过检查，六板全部通过原厂编译器的语义对照。结果为相对七项基线的配对增益中位数。

| 电路 | 日常 BMI | 同时开启整字还原 |
|---|---:|---:|
| RV32 Win95 | +1.54% | +1.87% |
| RV32 手动 + CSR | +1.51% | −2.13% |
| RV32 手动 | +3.42% | −3.14% |
| TCMIPS PAL | +1.02% | +1.31% |
| rand-1 | +1.07% | −1.25% |
| byte_lsr | −0.36% | +0.34% |

同字节 A/A 有过 +8.84% 的单对离群值，小差值需结合重复轮次解释。`tmp/general-2207/holdout/` 中的 `daily-pooled.json`、`final-pooled.json`、逐轮收据及 `README.md` 保留输入、命令和摘要。真实用户的未知电路仍待验收。

## 适用范围与限制

独立生成的移位计算核在本机打开 BMI 后快 27.96%。随机位线路族的 50 万次原生调用，整字还原从 0.11090 秒降至 0.05441 秒，四对 AB/BA 的结果摘要一致。该测量针对集中位运算。反馈电路实机拍率基本持平，增减机器指令数无法单独预测整板收益。本轮尚缺对真实板剩余时间的逐路径归因。微基准记录位于 `tmp/general-2207/target/` 与 `tmp/general-2207/lanes-speed/`。其他内存、控制流和位宽实验记录在 `tmp/general-2207/`，未作为发布配置。

## 正式部署与回退

`compile.dll` SHA-256 为 `4756fcf7a877616aadd0d61a75ebcc91d30952a861be7ce7a1f3edc9910da9ca`。Steam PID 58936 实载该 DLL，首个同请求的 CLI 与游戏产物及入口完全相同，游戏可执行映射中核对了全部 9,298 字节 `.text`。模块与机器码核验分别见 `tmp/general-2207/steam-loaded-modules.log` 和 `tmp/general-2207/steam-loaded/live.json`。

在工具树根目录执行，配置从下次编译起生效。

```powershell
py tools/perf_opt/steam_deploy.py configure host-bmi
py tools/perf_opt/steam_deploy.py configure general
py tools/perf_opt/steam_deploy.py configure clustered-selection
```

三行依次选择日常档、两项全开和本轮前七项。恢复整个部署前状态需先正常关闭游戏。

```powershell
py tools/perf_opt/steam_deploy.py close
py tools/perf_opt/steam_deploy.py restore tmp/general-2207/steam-backup/deployment.json
```
