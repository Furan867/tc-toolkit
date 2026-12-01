#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo 'usage: bash native/si/check_run_plan_specialize.sh SIMPLEXC_CLI OUTPUT_DIRECTORY' >&2
    exit 2
fi

cli=$1
work=$2
base=0x18000000000
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -O2)
mkdir -p "$work"
sha256sum "$cli" "$(dirname "$cli")/LLVM-C.dll"
g++ "${flags[@]}" native/si/{run_plan,demand_plan,run_plan_specialize_test}.cc \
    -o "$work/run_plan_specialize_test.exe"
"$work/run_plan_specialize_test.exe" "$work"
g++ "${flags[@]}" -g -c native/si/run_plan_specialize_host.cc -o "$work/host.o"

# Count instructions on each path from tc_main to its caller's return address.
# The plain O2 object contains no instruction counters or trace writes.
cat > "$work/count.gdb" <<'GDB'
set pagination off
set confirm off
break *tc_main
run
set $tick = 0
while $tick < 4
    if $pc != &tc_main || fixture_tick != $tick
        quit 1
    end
    set $return_pc = *(void **)$rsp
    set $instructions = 0
    while $pc != $return_pc && $instructions < 256
        if $pc != &thread_exit
            set $instructions = $instructions + 1
        end
        stepi
    end
    if $pc != $return_pc || $instructions == 0
        quit 1
    end
    printf "WORK %d %d\n", $tick, $instructions
    set $tick = $tick + 1
    continue
end
GDB

for polarity in false true; do
    for plan in original demand specialized; do
        region="$work/$polarity-$plan.si"
        program="$work/$polarity-$plan-plain"
        {
            printf 'const #TEST_BASE = Ptr %s\n' "$base"
            cat native/si/run_plan_trace.si
            echo 'run_sim: while true {'
            cat "$region"
            printf 'break\n}\n'
        } > "$program.si"
        "$cli" --src "$program.si" --obj-out "$program.obj"
        g++ "$work/host.o" "$program.obj" -o "$program.exe"
        "$program.exe" "$base" "$polarity" > "$program.ticks"
        if [[ $plan != original ]]; then
            cmp "$work/$polarity-original-plain.ticks" "$program.ticks"
        fi
        if [[ $plan == original ]]; then
            cat "$program.ticks"
            continue
        fi
        objdump -d --disassemble=tc_main "$program.obj" > "$program.asm"
        gdb -nx -batch -return-child-result -x "$work/count.gdb" \
            --args "$program.exe" "$base" "$polarity" > "$program.gdb.log" 2>&1
        counts=$(awk '
            $1 == "WORK" && NF == 3 {
                if ($2 != n || $3 < 1) exit 1
                printf "%s%d", n++ ? "/" : "", $3
            }
            /^PASS fixture bytes at every tick/ { passed = 1 }
            END { if (n != 4 || !passed) exit 1 }
        ' "$program.gdb.log")
        printf '%s %s O2 instructions per tick = %s\n' "$polarity" "$plan" "$counts"
    done
    printf 'PASS %s polarity original/demand/specialized tick comparison\n' "$polarity"
done
