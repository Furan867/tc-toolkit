#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 ]]; then
    echo 'usage: bash native/si/check_demand_plan_search_sites.sh OUTPUT_DIRECTORY' >&2
    exit 2
fi

work=$1

# Count uninstrumented tc_main instruction executions on the first four fixture ticks.
count_sites() {
    local program=$1 special=$2 entry offset mnemonic relative
    shift 2
    objdump -d --insn-width=16 --disassemble=tc_main "$program.obj" > "$program.sites.asm"
    awk -F '\t' '
        /<tc_main>:/ { entry = $1; sub(/[[:space:]].*$/, "", entry); next }
        entry != "" && $3 != "" {
            offset = $1
            sub(/^[[:space:]]+/, "", offset)
            sub(/:.*/, "", offset)
            split($3, insn, /[[:space:]]+/)
            print entry, offset, insn[1]
        }
    ' "$program.sites.asm" > "$program.site-map"
    test -s "$program.site-map"
    while read -r entry offset mnemonic; do
        relative=$((16#$offset - 16#$entry))
        printf 'break *((char *)&tc_main + %d)\n' "$relative"
        printf 'commands\n  silent\n  printf "SITE +0x%x %s\\n"\n  continue\nend\n' "$relative" "$mnemonic"
    done < "$program.site-map" > "$program.sites.gdb"
    gdb -nx -batch -return-child-result -ex 'set pagination off' -ex start \
        -x "$program.sites.gdb" -ex continue --args "$program.exe" "$@" > "$program.sites.log" 2>&1
    awk -v program="$program" -v special="$special" '
        /^SITE \+0x0 / { ++tick }
        /^SITE / && 0 < tick && tick <= 4 { ++all[tick]; if ($3 == special) ++hits[tick] }
        END {
            if (tick < 4) exit 1
            printf "%s %d/%d/%d/%d %s %d/%d/%d/%d\n", program,
                all[1], all[2], all[3], all[4], special, hits[1], hits[2], hits[3], hits[4]
        }
    ' "$program.sites.log"
}

for arm in original demand; do
    for op in quotient remainder; do
        count_sites "$work/divmod/$op-$arm" div "$op" "$arm"
    done
    count_sites "$work/legacy/shared-tt-$arm-plain" inc 0x18000000000 "$arm" plain tt
done
