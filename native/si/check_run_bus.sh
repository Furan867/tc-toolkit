#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo 'usage: bash native/si/check_run_bus.sh SIMPLEXC_CLI OUTPUT_DIRECTORY' >&2
    exit 2
fi

cli=$1
work=$2
base=0x18000000000
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -O2)
mkdir -p "$work"

g++ "${flags[@]}" native/si/run_plan.cc native/si/run_templates.cc native/si/run_bus_emit.cc \
    -o "$work/run_bus_emit.exe"
"$work/run_bus_emit.exe" > "$work/run_bus_region.si"
{
    printf 'const #TEST_BASE = Ptr %s\n' "$base"
    cat native/si/run_bus_trace.si "$work/run_bus_region.si"
    printf 'cycle += 1\n}\nstore(#TEST_BASE + 19, U8 cycle)\nbreak\n}\n'
} > "$work/run_bus.si"
"$cli" --src "$work/run_bus.si" --obj-out "$work/run_bus.obj" --timing
g++ "${flags[@]}" native/si/run_bus_trace.cc "$work/run_bus.obj" -o "$work/run_bus_trace.exe"
"$work/run_bus_trace.exe" "$base"
