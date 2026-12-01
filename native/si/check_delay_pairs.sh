#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo 'usage: bash native/si/check_delay_pairs.sh SIMPLEXC_CLI OUTPUT_DIRECTORY' >&2
    exit 2
fi

cli=$1
work=$2
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -O2)
mkdir -p "$work"
sha256sum "$cli" "$(dirname "$cli")/LLVM-C.dll"
g++ "${flags[@]}" native/si/{run_plan,run_templates,run_delay_pairs_test}.cc -o "$work/run_delay_pairs_test.exe"
"$work/run_delay_pairs_test.exe" "$work/run_delay_pairs.si"
"$cli" --src "$work/run_delay_pairs.si" --obj-out "$work/run_delay_pairs.obj" --timing
g++ "${flags[@]}" native/si/run_delay_pairs_host.cc "$work/run_delay_pairs.obj" -o "$work/run_delay_pairs_host.exe"
"$work/run_delay_pairs_host.exe"
