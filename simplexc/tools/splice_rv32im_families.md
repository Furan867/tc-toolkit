# RV32IM request 2 四族整板离线验收

Windows x64、Git Bash。从包含此工具的 Git 工作树根运行。`driver` 和 simplexc 从本工作树构建。`asset` 与四份 `combined.prepared` 使用本机留存的同请求证据，均为只读输入。独立主机回放使用资产内的原厂 DLL 和 RAM 镜像。`work` 须为新的输出路径。

```bash
main=D:/home/code-proj/Agent/proj/tc/tc-toolkit
repo="$(pwd -W)"
asset="$main/tmp/si-feedback/rv32im-v6-02"
wave="$main/tmp/shared-run/integration-wave2"
work="$repo/tmp/shared-run/release-board-tool/repro-$(date -u +%Y%m%dT%H%M%SZ)"
mkdir -p "$work"
export PYTHONPATH="$main/tmp/pydeps"
TC_LLVM_DIR="$main/simplexc/.deps/llvm" cmake --preset mingw -S simplexc
cmake --build simplexc/build/cmake --target simplexc_cli objs
g++ -std=c++20 -Wall -Wextra -Wpedantic -Werror -O2 \
    native/si/run_plan.cc native/si/run_templates.cc native/si/run_family_test.cc \
    -o "$work/run_family_test.exe"

python -X utf8 -B "$repo/simplexc/tools/splice_rv32im_families.py" \
    --archive "$asset/request" --driver "$work/run_family_test.exe" \
    --slice-buffer "$wave/final-baseline/both/combined.prepared" \
    --constants "$wave/final-baseline/constants/combined.prepared" \
    --pure "$wave/final-plugins/pure/combined.prepared" \
    --packing "$wave/final-plugins/packing/combined.prepared" \
    --work "$work/compose"
```

四路各发射 221、67、145、45 条。`composition.json` 记录每条替换记录的唯一归属、14 条重叠和输入原版版本。验收为替换 464/692，保留 228 条，网 2189 的唯一发布者 #290 在原 SI 第 9647 行产生七个读者使用的版本，含 #304。驱动通过 `--origins` 给所有发射定义归属，四路 `RESULT` 与定义的摘要取自先前通过的整板组合。旧切片/缓冲的两字段 `RESULT` 按 pin 0 比对，新旧 stdout 均按 LF 计算摘要。

```bash
checker="$repo/simplexc/tools/check_rv32im_archive.py"
replay() {
    python -X utf8 -B "$checker" --asset-root "$asset" --archive "$asset/request" "$@"
}
replay --candidate "$work/compose/candidate.si" --work "$work/startup"
replay --candidate "$work/compose/candidate.si" --work "$work/archive" --commit-window archive
replay --candidate "$work/compose/candidate.si" --work "$work/diagnostic" --commit-window diagnostic

# 负例的判据包括退出码和首拍的具体状态差异。
rc=0
replay --candidate "$work/compose/wrong-next-pc.si" --work "$work/mutant" || rc=$?
test "$rc" -eq 1 && \
    grep -F "期望 ['0x80000000', '0x00000413', '0x80000004', '0x00000000', '0x00000000']，实测 ['0x80000000', '0x00000413', '0x00000000', '0x00000000', '0x00000000']" \
        "$work/mutant/candidate.host.log"

python -X utf8 -B -m unittest discover -s simplexc/tools -p 'test_*rv32im*.py'
```

- 五拍各自符合指令推导，双方逐拍完全一致。
- 真实 RAM 从 −1 单次提交到 262143，共 262144 拍。核对提交、PC、取指、下一 PC、32 个寄存器和七区 SHA-256。
- 诊断 ROM 从 −1 单次提交到 17，共 18 拍。除上述对照外，检查最终 JAL 的 PC 和诊断程序的商、余数及寄存器结果。
- 负例只把 #210 对网 2902 的发布改成 `U32 0`。首拍 PC 与取指仍相同，下一 PC 实测 `0x00000000`，期望 `0x80000004`。

`original.si` 是已核归档的对照及两臂共有的外壳，`identity.json` 与编译日志记录输入摘要，两个 `*.jsonl` 记录 RAM 和回放结果。长窗比较提交点状态。原始工作记录见[四族整板组合](../../docs/notes/2026-12-01-rv32im-family-board.md)。
