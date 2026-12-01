#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo 'usage: bash native/si/check_u32_divmod.sh SIMPLEXC_CLI OUTPUT_DIRECTORY' >&2
    exit 2
fi

cli=$1
work=$2
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -O2)
mkdir -p "$work"
sha256sum "$cli" "$(dirname "$cli")/LLVM-C.dll"
g++ "${flags[@]}" native/si/{run_plan,run_templates,demand_plan,run_u32_divmod_test}.cc \
    -o "$work/run_u32_divmod_test.exe"
"$work/run_u32_divmod_test.exe" "$work"
g++ "${flags[@]}" -g -c native/si/run_u32_divmod_host.cc -o "$work/run_u32_divmod_host.o"

compile() {
    local program=$1
    "$cli" --src "$program.si" --obj-out "$program.obj" --timing
    g++ "$work/run_u32_divmod_host.o" "$program.obj" -o "$program.exe"
}

count_div() {
    local op=$1 arm=$2 program=$3 counts entry address
    objdump -d --disassemble=tc_main "$program.obj" > "$program.asm"
    # The COFF offsets are relative to tc_main. GDB resolves the linked address after ASLR.
    awk -F '\t' '
        /<tc_main>:/ { entry = $1; sub(/[[:space:]].*$/, "", entry); next }
        entry != "" && $3 ~ /^div[[:space:]]/ {
            address = $1
            sub(/^[[:space:]]+/, "", address)
            sub(/:.*/, "", address)
            print entry, address
        }
    ' "$program.asm" > "$program.sites"
    test -s "$program.sites"
    while read -r entry address; do
        printf 'break *((char *)&tc_main + %d) if fixture_tick >= 0\n' "$((16#$address - 16#$entry))"
        printf '%s\n' 'commands' '  silent' '  printf "DIV HIT %d\n", fixture_tick' '  x/i $pc' '  continue' 'end'
    done < "$program.sites" > "$program.gdb"
    gdb -nx -batch -return-child-result -ex 'set pagination off' -ex start \
        -x "$program.gdb" -ex continue --args "$program.exe" "$op" "$arm" > "$program.gdb.log" 2>&1
    counts=$(awk '
        /^DIV HIT [0-3][[:space:]]*$/ { ++hits[$3 + 0]; ++observed }
        /=>.*:[[:space:]]+div[[:space:]]/ { ++div }
        /^PASS fixture bytes/ { passed = 1 }
        END {
            if (!passed || observed != div) exit 1
            printf "%d/%d/%d/%d", hits[0], hits[1], hits[2], hits[3]
        }
    ' "$program.gdb.log")
    printf '%s %s O2 div hits 00/01/10/11 = %s\n' "$op" "$arm" "$counts"
    case "$arm:$counts" in
        original:1/1/1/1|strict:1/1/1/1|demand:0/1/1/1) ;;
        demand:1/1/1/1) echo 'O2 retained all four divisions' ;;
        *) echo 'unexpected division path counts' >&2; return 1 ;;
    esac
}

compile "$work/cascade"
"$work/cascade.exe" cascade
compile "$work/word-cascade"
"$work/word-cascade.exe" word-cascade
for op in quotient remainder; do
    for arm in original demand strict; do
        program="$work/$op-$arm"
        compile "$program"
        "$program.exe" "$op" "$arm"
        count_div "$op" "$arm" "$program"
    done
done
