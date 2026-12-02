# 互斥总线 HIR 试点

`simplexc_cli --exclusive-buses` 启用试点，默认关闭。对照时两臂用相同的 `--src`、`--stdlib` 和 O2 构建。命中日志给出声明的源位置、本地名和驱动数。

试点接受 `mode_run` 同一块内的定宽无符号 OR/AND 累积。完整写集合须匹配受守卫的同值贡献，AND 的全部读点须匹配结算。证明按各读点的到达版本解释守卫，每对守卫至多枚举十个输入位。单次保存的未知输入可以成为独立符号量。存在引用逃逸、未知写或未知 AND 读者时保留该网的原发射。

没有驱动时，总线值为零且未驱动。至多一个驱动时，直接赋值等价于 OR，原冲突条件恒假。有效位改由是否曾驱动计算，因此能区分零值驱动与高阻。守卫、可见值写、缓存和提交仍在原位置，refresh 沿用原发射。

## 复跑

在 Windows 仓库根运行。工作目录须是新目录。

```sh
python simplexc/tools/build.py simplexc_cli objs
python -B simplexc/tools/check_exclusive_buses.py simplexc/build/simplexc_cli.exe tmp/bus-fixture-check
```

两臂分别执行 O2 产物，并用独立模型检查每个输入的整页内存。负例涵盖冲突、显式守卫写、引用守卫写、额外驱动写和未知累积器读者。每个负例均比较两臂的 IR、blob 和 sidecar 字节。

归档复跑入口和原始产物见 `tmp/shared-run/high-concurrency/bus-impl`。输入来自同请求捕获，经独立的四网证明交叉核验。两臂加载实际保存的镜像，逐字节核对六个检查点直至第 65,536 拍。另复跑历史双驱负例和守卫版本变异。
