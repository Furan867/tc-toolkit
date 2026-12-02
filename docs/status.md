# 状态

## 当前交付

RV32IM-11-19 已超过 100 MHz 阶段目标。最终同一 DLL 的四对 AB/BA 实机测得原四项与七项组合的显示主频中位数为 62.835、120.736 MHz，实际拍率中位数为 62.781、120.660 Mtick/s。四对实际拍率增益中位数 +92.34%。首开使用真实程序与设备 RAM，核过同请求机器码采纳。另一次六项与七项测试的七项实际中位数为 121.470 Mtick/s。

正式 Steam 构建 `25294874` 使用原游戏 SI 发射和 simplexc。已配置 `clustered-selection`，即此前四项加 `selection_networks`、`decoder_dispatch`、`clustered_decoder_dispatch`。普通启动后已核 DLL 路径、摘要、首个编译请求及可执行内存中的全部 `.text`。本轮起点 `849fc1e` 有独立 Git 基线。

[发布报告、正确性、复跑及关闭与回退](notes/2026-12-02-general-simulation-release.md) · [用户操作命令](../tools/perf_opt/README.md) · [原始实机收据及独立复算](../tmp/sim-1947/live/final-private/README.md) · [宿主热点](../tmp/sim-1947/final-hotspots/README.md)

## 下一步

七项组合的剩余热点集中在设备 RAM、屏幕槽、PC 状态更新和取指的共同路径。需要进一步分辨写入、地址依赖和取指的耗时，并测更多非 CPU 电路的全速吞吐。rand-1 和 byte_lsr 已核反馈、刷新和首停拍。多级分派另有小幅离线收益，尚无相对正式七项的实机验收。

历史架构、独立 SI 重发射与早期实验见[优化审视交接](notes/2026-12-02-simulation-optimization-review-handoff.md)、[前次 Steam 交接](notes/2026-12-02-steam-deployment-handoff.md)及[策略](strategy.md)。
