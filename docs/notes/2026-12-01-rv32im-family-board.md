# RV32IM 多族组合的整板离线对照

目标构建 `25294874`，RV32IM request 2，源 SI SHA-256 `959be75f720a0971cc6a414ae3878519aaaeba84287a3d3a7174da1279dad950`。本次测候选发射片段与其余原版动作的交接。原始编译器生成 run 外围与未替换的元件块，候选通过已核端口映射发布到原网变量。

- 切片、缓冲共 221 条的候选和参考各过 84 组向量的整页核对。原始动作 #208 读取网 2880 当时的 OR 值，父件稍后结算有效性。将 221 条放回整板，固定 simplexc/O2 下原样与候选五拍 PC、取指、寄存器观测相同。运行 262,144 拍后核对提交点、32 个寄存器及七个映射区摘要。[族判据](../../tmp/shared-run/lead-family-review/full221.log) · [整板复跑](../../tmp/shared-run/lead-family-review/board221/replay.log)
- 组合四组输出，记录数分别为 221、67、145、45，常量与纯逻辑重叠 14 条。按原始动作位置替换 **464/692** 条，留下 228 条原样记录。每个族各自的已验收驱动输出普通 SI 定义。测试为四份代码分配独立局部变量名，在生产者位置公布真实端口网值。未替换的下游元件在原位置读取。测试器逐块核对输出变量和直接可见的效果，并保持 run 区间以外的源码字节。[组装脚本](../../tmp/shared-run/lead-family-review/splice_many.py) · [四组发射结果及候选](../../tmp/shared-run/lead-family-review/board-many/)
- 五拍通过指令推导。原始 RAM 连续 262,144 拍和实含除法的 18 拍 ROM，两个产物的提交拍、PC/取指/下一 PC、全部寄存器及七个映射区摘要一致。将 #210 的发布值置零，归档检查器在第 0 拍检出下一 PC `0`，期望 `0x80000004`。[提交点对照](../../tmp/shared-run/lead-family-review/board-many/compare.json) · [故障输出](../../tmp/shared-run/lead-family-review/board-many/mutant/candidate.host.log)

复跑测试先从本机留存的四组发射结果运行 `python -X utf8 -B tmp/shared-run/lead-family-review/splice_many.py`。随后用 `simplexc/tools/check_rv32im_archive.py` 的 `--candidate` 参数传入 `tmp/shared-run/lead-family-review/board-many/candidate.si`，指定新的 `--work`。长窗使用已验 `pure-reuse/probe.py` 的 `run <blob> 262143` 和 `run <blob> 17 --fixture`，比较两侧 `commit` 的逻辑字段与 `outputs` 全部字段。此次组合覆盖纯运算的指定投影。完整 `mode_run` 接入还需把状态、总线、外设、原生顺序和整请求回退纳入同一生产入口。
