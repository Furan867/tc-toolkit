# RV32IM request 2 离线五拍复跑

在 Windows x64 的 Git Bash 中从工具集根目录运行。需要 Windows Python 和本工作树的 simplexc CLI、LLVM DLL 及运行时对象。如果还未构建，指定本机 LLVM SDK 后构建所需目标。

```bash
TC_LLVM_DIR=/path/to/llvm-sdk cmake --preset mingw -S simplexc
cmake --build simplexc/build/cmake --target simplexc_cli objs
```

`--asset-root` 指向 `rv32im-v6-02` 资产目录，内含 `plan.json`、`game/`、`home/` 和归档预期 SI。`--archive` 指向已核的 `request/`，可单独指定。两者均只读。`--work` 需要一个新目录并位于两者之外。省略 `--candidate` 时只跑归档原样，有候选时传入完整 SI，归档 run 发射段前后的字节（含换行）必须完全相同。

```bash
asset_root=D:/home/code-proj/Agent/proj/tc/tc-toolkit/tmp/si-feedback/rv32im-v6-02
archive="$asset_root/request"
work=tmp/shared-run/rv32im-check
checker=simplexc/tools/check_rv32im_archive.py
python -X utf8 -B "$checker" --asset-root "$asset_root" --archive "$archive" \
    --candidate "$archive/request.si" --work "$work/aa"
grep '"phase": "tick"' "$work/aa/original.jsonl"
cmp <(grep '"phase": "tick"' "$work/aa/original.jsonl") \
    <(grep '"phase": "tick"' "$work/aa/candidate.jsonl")
```

两臂均使用工作树的 simplexc `default<O2>` 和默认代码生成优化级别，分别在采用同一归档内存布局的宿主进程里复位和运行。`identity.json` 存归档字节区间及输入指纹，`*.compile.log` 存编译输入和 sidecar 的摘要，`*.jsonl` 存宿主 PID、产物身份、复位区和活动 RAM 核验以及逐拍结果。目标拍 0 提交从复位拍号 −1 开始的首条指令。每臂分别按已核程序检验目标拍 0–4 的命令提交、PC、取指字、下一 PC、x1、x2 和外部回调，再逐拍比较记录。

## 拒绝路径

`--omit-program` 在最后执行的一臂省略主 RAM 播种。预期进程返回 1，`omit/original.jsonl` 的主 RAM 行显示命令号 0、两处摘要均与预期不符，随后正常退出，全程无 `tick` 行。

```bash
python -X utf8 -B "$checker" --asset-root "$asset_root" --archive "$archive" \
    --omit-program --work "$work/omit"
```

改动候选的第一个字节后再运行，预期返回 1 并报告 run 范围错误。此时 `outside/` 尚未创建。

```bash
python -B -c 'from pathlib import Path; import sys; s = Path(sys.argv[1]).read_bytes(); Path(sys.argv[2]).write_bytes(bytes((s[0] ^ 1,)) + s[1:])' \
    "$archive/request.si" "$work/outside-run.si"
python -X utf8 -B "$checker" --asset-root "$asset_root" --archive "$archive" \
    --candidate "$work/outside-run.si" --work "$work/outside"
```

覆盖仅限该程序的启动、顺序取指、JAL 和这五拍的指定状态。候选 SI 应来自可信生成器，字节边界只约束替换范围。外设输入、完整状态等价、长窗和游戏内性能需要各自的验收场景。
