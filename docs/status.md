# 状态

## 当前路线

下一版主攻 simplexc 的条件数据流。第一处产品改动是在 LLVM O2 及已有译码优化之后处理仍然急切求值的选择器。HIR 从可观察效果反推各个值版本的读者需求。SI 拓扑用于核对驱动、元件边界和同请求的发射顺序，并保留扩大重发射覆盖的路线。[执行计划](superpowers/plans/2026-12-03-general-demand-route.md)

两种前端原型均能推导双读者条件，在两者都不需要时跳过整条链，并在第三个严格读者存在时保留原序。冻结的后端区域候选相对日常基线，在手动 RV32、Win95、手动 +CSR 的离线整板回放配对中位分别为 +3.88%、+7.54%、+1.19%。PAL 的基线 IR 往返产物不一致。私有实机验收是下一项发布门。[同源实验与复跑](notes/2026-12-03-demand-route-evidence.md)

SI、HIR、计数和三个后端对照臂在本地研究分支 `research/demand-route-prototypes`（`1d1d7aa`），不随 `main` 发布。原始样本和编译收据在本机 `tmp/route-2321/`，不随仓库分发。

## 实测设施

[SDK 私有实机入口](../tools/resident_board_control/README.md) 支持新板取证、原厂及 simplexc 的同负载 A/B 和离线复算。[离线 CPU 回放](../simplexc/tools/bench_cpu_replay.md) 支持已有产物直接对照，先验语义再做定拍配对。已验反馈板 ABBA、实机 RV32 ROM、独立计数器板和 RV32 离线回放；这轮只验设施，不作优化发布。[实测收据](notes/2026-12-08-sdk-bench-infrastructure.md)

## 构建

[LLVM 准备方式](../README.md#准备-llvm)支持直接使用本地安装或离线导入镜像包，不要求安装 `zstd.exe`。

## 日常游戏

Steam 构建 `25294874` 当前安装 `14582db` 交付的 `host-bmi` 档。本次选型使用隔离编译器与归档回放。日常版的手动 RV32 实机为 71.843 → 74.424 Mtick/s，两类反馈板基本持平。[正式安装、正确性、配置及回退](notes/2026-12-02-multiboard-general-release.md)
