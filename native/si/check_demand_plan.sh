#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo 'usage: bash native/si/check_demand_plan.sh SIMPLEXC_CLI OUTPUT_DIRECTORY' >&2
    exit 2
fi

cli=$1
work=$2
base=0x18000000000
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -O2)
mkdir -p "$work"

g++ "${flags[@]}" native/si/run_plan.cc native/si/demand_plan.cc native/si/demand_plan_test.cc \
    -o "$work/demand_plan_test.exe"
"$work/demand_plan_test.exe" "$work"

for fixture in false-dense false-sparse true-dense true-sparse; do
    for plan in original demand; do
        for mode in plain trace; do
            printf '%s %s %s\n' "$fixture" "$plan" "$mode"
            region="$work/$fixture-$plan.si"
            program="$work/$fixture-$plan-$mode"
            {
                printf 'const #TEST_BASE = Ptr %s\n' "$base"
                cat native/si/run_plan_trace.si
                echo 'run_sim: while true {'
                if [[ $mode == trace ]]; then
                    awk '
                        { print }
                        /let runv[0-9]+ = U8 \(runv[0-9]+ \+ runv[0-9]+\)/ { print "record_event(U8 2, " $2 ")" }
                        /store\(#SIMULATION_STATE \+ 1,/ { print "record_event(U8 1, load(<U8>, #SIMULATION_STATE + 1))" }
                        /store\(#SIMULATION_STATE \+ 0,/ { print "record_event(U8 3, load(<U8>, #SIMULATION_STATE + 0))" }
                        /store\(#RUN_OUTPUT \+ 0,/ { print "record_event(U8 4, load(<U8>, #RUN_OUTPUT + 0))" }
                    ' "$region"
                else
                    cat "$region"
                fi
                printf 'break\n}\n'
            } > "$program.si"
            "$cli" --src "$program.si" --obj-out "$program.obj"
            g++ "${flags[@]}" native/si/run_plan_trace.cc "$program.obj" -o "$program.exe"
            "$program.exe" "$base" "$plan" "$mode"
        done
    done
done
