#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 ]]; then
    echo 'usage: bash native/si/check_slice117.sh SIMPLEXC_CLI OUTPUT_DIRECTORY' >&2
    exit 2
fi

cli=$1
work=$2
flags=(-std=c++20 -Wall -Wextra -Wpedantic -Werror -O2)
mkdir -p "$work"
g++ "${flags[@]}" native/si/{run_plan,run_templates,run_slice117_test}.cc -o "$work/run_slice117_test.exe"
"$work/run_slice117_test.exe" "$work"
for arm in candidate reference cross-record; do
    "$cli" --src "$work/$arm.si" --obj-out "$work/$arm.obj"
    g++ "${flags[@]}" native/si/run_slice117_host.cc "$work/$arm.obj" -o "$work/$arm.exe"
    "$work/$arm.exe" "$work/vectors.txt" "$arm"
done
