# 2026-12-02 Steam 安装与接手记录

本记录对应 18:11:50 北京时间截止的 120 分钟交付窗。窗口内的实机测量和产物以 `18070f5` 的归档为准。Steam 安装在窗口结束后于约 18:53 完成离线编译核验。收益、测量限制和私有复跑入口见 [四项优化交付](2026-12-02-four-hir-release.md)。

## 当前真实安装

- 游戏为 Steam 构建 `25294874`，目录 `F:\opt\SteamLibrary\steamapps\common\Turing Complete`。已部署的 `compile.dll` SHA-256 为 `5d2595b1d41cfb3c827e62a36e5deb663597c89b05b78a5e23581abb3243977b`，由主树 `18070f5` 的 `hook` 目标构建。保留的原厂 `compile_real.dll` SHA-256 为 `95a1de0c1cda0844946435a846e64b45a18af5575221c3dab169074b91e60aec`。Steam EXE 与动态库的已核构建一致。安装操作未改存档、引擎或真实游戏资产。
- 游戏原有发射器生成 SI。转发层读取仓库根 `opt.ini` 的 `[opt]`，每次编译按 `compiler` 决定后端。`ref` 使用原厂，`ours_with_fallback` 优先用 simplexc，允许回退的失败交原厂。`exclusive_buses`、`fold_bit_broadcasts`、`division_demand`、`multiply_demand` 是 simplexc 的 HIR 开关。游戏调用和独立 CLI 都接入四项。启动菜单也会编译，已验流程是先用 `ref` 到主菜单，再切换，下一次编译才生效。
- 2026-12-02 19:14 北京时间的读取结果为 `compiler=ours_with_fallback`、四项 `on`、`stdlib=on`、`rewrite=off`、`toolkit_root` 指向仓库的 `tmp/real-game-hir`。再接手先查当前文件和 PID。该目录 `tmp/hook/manifest.tsv` 是当前的编译记录，下次加载会清理。`impl=ours` 表示自研编译成功。编译记录可查是否回退，实载机器码和吞吐需要另有收据。
- 已安装 DLL 对同一归档 RV32IM 源的 `ref`、四关、四开编译通过。四关／四开的产物分别为 `0a386bbc…` 和 `c5035756…`，与私有交付的同源产物摘要一致。可核 `tmp/real-game-hir/check-{ref,off,on}.manifest.tsv`。当前正式安装的自由运行应由用户操作，已接受的实机速度读数来自私有副本。
- 回滚原件是 `tmp/real-game-hir/compile.previous.dll` 与 `opt.previous.ini`。用 `sha256sum -c tmp/real-game-hir/backup.sha256` 校验。确需回滚时关闭游戏，核对当前安装摘要，将旧转发 DLL 恢复为 `compile.dll` 并还原仓库根 `opt.ini`。本次回滚目标是部署前的转发层和配置，原厂 `compile_real.dll` 留在原位置。现有临时控制脚本为 `tmp/real-game-hir/Set-GameHir.ps1`，用户已指定后续交付 Python 入口，供 pwsh 调用。

## 下一次接手

- 用户要在自己的 Steam 游戏内自由打开电路验证。验收入口包括可回滚部署、正常启动、解释配置归属和用户能实际操作的切换方式。说明先于新脚本。用户用 Windows Terminal／pwsh，入口脚本用 Python，汇报里的文件名附纯文本路径，篇幅按负责人汇报控制。此前私有跑分启动器是内部复跑入口。
- 独立 SI 发射器位于游戏生成 SI 的上游。目前入口读归档并做离线发射与差分，`simplexc/tools/splice_rv32im_families.md` 给出复跑。整板独立发射需要真实请求的原生顺序、实际采纳与整请求回退测试。Steam 配置当前只控制编译端。
- 本窗前半段已有四项可测版本。原序 21 次速度波动拒收，随后 20 次正式候选对照启动只闭合三对。最后阶段仍在补测，正式部署准备和用户交付确认排在窗口之后。下次时间盒开跑前确定中间检查点、部署的保留时段和测量失败停点，开跑前固定成果交付形态。达到停点即提交已验证的版本、范围和缺口。
