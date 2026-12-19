#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SX="$ROOT/simplexc"
BUILD="$SX/build/linux"
OBJS="$BUILD/objs"
mkdir -p "$OBJS" "$BUILD/shell" "$BUILD/core"

CXX="${CXX:-g++}"
CC="${CC:-gcc}"
LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"

if ! command -v "$LLVM_CONFIG" >/dev/null 2>&1; then
    echo "error: $LLVM_CONFIG not found. Install LLVM development packages or set LLVM_CONFIG=..." >&2
    exit 1
fi

LLVM_INC="$("$LLVM_CONFIG" --includedir)"
LLVM_LIBDIR="$("$LLVM_CONFIG" --libdir)"
LLVM_LIBS="$("$LLVM_CONFIG" --libs core native x86 passes)"

echo "[1/4] Building embedded ELF64 runtime objects (entry_shim.o, rt_min.o)..."
"$CC" -c "$SX/shell/entry_shim.S" -o "$OBJS/entry_shim.o"
"$CXX" -std=c++23 -O2 -fno-pic -fno-pie -fno-stack-protector -Wall -Werror \
    -c "$SX/runtime/rt_min.cc" -o "$OBJS/rt_min.o"

echo "[2/4] Generating embedded_objs.cc..."
python3 "$SX/tools/gen_embedded_objs.py" \
    --objs-dir "$OBJS" \
    --out "$BUILD/shell/embedded_objs.cc"

echo "[3/4] Compiling simplexc core + Linux libcompile.so wrapper..."
CORE_SRCS=(
    "$SX/frontend/decls.cc"
    "$SX/frontend/lexer.cc"
    "$SX/frontend/parser.cc"
    "$SX/frontend/frontend.cc"
    "$SX/frontend/ast_dump.cc"
    "$SX/frontend/json.cc"
    "$SX/codegen/module_build.cc"
    "$SX/codegen/codegen.cc"
    "$SX/codegen/bit_lanes.cc"
    "$SX/codegen/decoder_dispatch.cc"
    "$SX/codegen/asm_x64.cc"
    "$SX/codegen/llvm_ffi.cc"
    "$SX/sema/analyze.cc"
    "$SX/sema/bit_broadcast.cc"
    "$SX/sema/demand_guards.cc"
    "$SX/sema/exclusive_buses.cc"
    "$SX/sema/layout.cc"
    "$SX/sema/types.cc"
    "$SX/assemble/assemble.cc"
    "$SX/shell/simplexc_core.cc"
    "$BUILD/shell/embedded_objs.cc"
)

LLVM_INC_FLAGS=()
if [[ "$LLVM_INC" != "/usr/include" ]]; then
    LLVM_INC_FLAGS=(-isystem "$LLVM_INC")
fi

OBJ_FILES=()
PIDS=()
for src in "${CORE_SRCS[@]}"; do
    base="$(basename "$src" .cc)"
    out="$BUILD/core/${base}.o"
    OBJ_FILES+=("$out")
    "$CXX" -std=c++23 -O2 -fPIC -fvisibility=hidden -Wall -Werror \
        -I"$SX" "${LLVM_INC_FLAGS[@]}" \
        -c "$src" -o "$out" &
    PIDS+=($!)
done

WRAPPER_OBJ="$BUILD/core/libcompile_linux.o"
"$CC" -std=c11 -O2 -fPIC -fvisibility=hidden -Wall -Werror \
    -DTC_TOOLKIT_ROOT="\"$ROOT\"" \
    -I"$SX/shell" \
    -c "$ROOT/native/compile/libcompile_linux.c" -o "$WRAPPER_OBJ" &
PIDS+=($!)

for pid in "${PIDS[@]}"; do
    wait "$pid"
done

echo "[4/4] Linking $BUILD/libcompile.so..."
"$CXX" -shared -fPIC \
    "$WRAPPER_OBJ" "${OBJ_FILES[@]}" \
    -L"$LLVM_LIBDIR" -Wl,-rpath,"$LLVM_LIBDIR" $LLVM_LIBS -ldl -lpthread \
    -o "$BUILD/libcompile.so"

echo "Built: $BUILD/libcompile.so"
ls -lh "$BUILD/libcompile.so"
nm -D "$BUILD/libcompile.so" | grep " T "
