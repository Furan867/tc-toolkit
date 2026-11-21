# 硬件 IR 探索交接

**停止点：可行性已验证，主 IR 尚未选型；没有已部署的通用后端，也没有可信的提速结论。** 下一会话以 [选型方向](2026-11-21-hardware-ir-decision-direction.md) 为入口。非 CPU 吞吐验证没有做，不列为继续前置任务。

## 可复用的工作

- [生成前图](2026-11-20-pre-simplex-graph-spike.md)：游戏给出已展开、已连网的元件、引脚、驱动、状态和回放信息；获取点是 build `25294874` 的事实，不是稳定接口。
- [独立执行核](2026-11-20-hardware-ir-stage1.md) / [混合执行](2026-11-20-hardware-ir-regions.md)：临时 IR 能解释和直接生成原生小电路；复杂板可按图选择并在原运行路径里替换纯计算区域，未覆盖的状态、内存、外设和刷新仍留给原执行器。负例确认真实冲突没有被删除，非 CPU 夹具编译为完全相同的机器码。不要把这些当作已选定的 IR 或通用后端。
- [带镜像 A/B](2026-11-20-hardware-ir-loaded-ab.md)：缺 RAM 镜像的早期实机结果只作接线和机制证据。验明镜像后可确定自动产物和程序都确实运行，但测得差异不足以证明提速。早期单板手写 ALU guard 已结束，见 [该轮记录](2026-11-19-rv32im-guard-008.md)。
- 仓库语料：`simplexc/corpus/rv32im/rv32im-2026-11-19.si` 是 `rv32im-1119` 快照，原 M3 参考输入及产物不替换。复跑对照仍用 `simplexc` CLI 与 `simplexc/tools/host/`；没有改游戏分发路径。

## 本地归档和撤回

- 忽略目录里原来的工作材料保留；关键源文件、配对图和 `.si`、生成的电路产物、离线对照片段及 A/B 记录另存 `data/research/2026-11-21-hardware-ir-handoff.zip`。归档 SHA-256：`278a0ac211b13d40f780b91c9bb9f0560c00c7d14a2f570a1fcd8610fe30071a`；其中 `manifest.sha256.json` 列出每个成员，解压前校验。压缩包在本机，不入 Git；需跨机器交接时先另存。没有把正式游戏 DLL/EXE、玩家存档、ROM 镜像或私有 profile 打进去。
- 原型的主路径是 `tmp/route-validation/live/fixture/`；首次离线重跑：`bash tmp/route-validation/live/fixture/check_region_pair.sh <新标识>`。压缩包恢复源码和证据，不替代本机构建依赖、历史配置和私有游戏资源；现有工作目录保留，可先直接复跑。`emit_object.cc` 是对现有 LLVM SDK 的临时驱动，游戏捕获和测速脚本不是正式产品。
- `native/backend/simplexc.c` 的 `experimental_rv32im_guard` 已从工作区撤回，准确补丁存 `data/research/2026-11-19-rv32im-guard-experiment.patch` 和上述归档；`git apply --check <补丁>` 可验证独立可恢复。无需为后续 IR 选型重新安装这段试验。
- 收尾只读核对：正式 `compile.dll` 等于早期部署前备份，仓库 `opt.ini` 也等于当时备份；原板与 RAM 镜像的摘要未变，没有运行中的私有游戏或 loader。最新逐拍复验不启动游戏，不续跑性能测量。
