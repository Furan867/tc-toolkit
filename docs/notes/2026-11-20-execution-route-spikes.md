# 执行路线验证：字级总线融合与局部跨拍计时

范围：离线验证两个可丢弃的原型，未部署游戏、未改变正式编译链。原型和日志留在本地忽略目录 `tmp/route-validation/`。

## 空间：OR/AND 汇聚改为字级选择

- `PYTHONIOENCODING=utf-8 python tmp/route-validation/spatial/check.py` 用现有前端的语法树扫描 `rv32im-1119` 的 `mode_run`。30 条 OR/AND 汇聚中有 10 条多驱动；试探规则选中 4 条：两条一位同值驱动，两条 32 位总线的驱动条件比较同一个选择值与不同常量。其余 6 条未获互斥证明。合成用例接受与拒绝各 3 个；不同值的重叠驱动必须保留原停机结果。规则不是可入库的证明：通用匹配不能忽略位宽转换和读写顺序。
- `PYTHONIOENCODING=utf-8 python tmp/route-validation/spatial/compare_run.py --skip-ablation` 生成离线对照。对 `build/{base,fused}.obj` 用 `objdump -d --insn-width=16 -j .text -M intel` 过滤有助记符的行，4388 → 4430；只融合单条时有增有减。这是整段静态机器码计数，不是执行路径的指令成本或仿真吞吐。
- `build/{base,fused}.{seq24,rom12,rom_lui}.jsonl` 的三轮宿主观测无差异，其中一轮中间漏采了一个 cycle。只扰动单条总线的覆盖探针在两条一位总线上能改变观测，但两条字级总线上都没获得动态覆盖证据。不能把零差异当成字级替换验收。本写法不进入正式编译器；不能据此否定其他空间合并方式。

## 时间：仍逐拍执行密集逻辑，计数状态局部推迟求值

- `tmp/route-validation/temporal/timer.cc` 对比逐拍更新计时器与直接算下一次回卷。两版的密集逻辑都逐拍执行，原型也每拍比较回卷截止点；只在读或批末计算局部计数。模型支持批界使能/复位、批内读值、回卷事件与停机，不模拟 TC 的所有副作用。
- 初次计时用的是 `start=12345, period=997`，超出参考实现合同 `start < period`，不能比较。改为 `start=381`，每组计时前新增逐字段相等断言。`g++ -std=c++23 -O3 -Wall -Wextra -Werror tmp/route-validation/temporal/timer.cc -o tmp/route-validation/temporal/timer-accepted.exe`，再执行该程序 `check`，输出 `0 case(s) mismatched`。测试覆盖回卷当拍读取、禁用、复位及首事件停机。
- `timer-accepted.exe bench 8000000` 连跑三次，各取五组顺序交替的对照中位数，见 `bench-accepted.log`。每 4093 拍或每 32 拍读取时，试验比基线耗时比为 0.989–1.021；每拍读取时为 1.370–1.385，反汇编中读值求余为 `div`。这个原型只是把一次逐拍递增与比较换成逐拍检查是否到达截止拍，稀疏读也没量到收益；不由此推断跨拍加速普遍无效。如要再试，瓶颈应是可整段不执行的区域，或多个区域能共用一次事件边界，而不是把每个便宜计数器各自挂进每拍调度。
