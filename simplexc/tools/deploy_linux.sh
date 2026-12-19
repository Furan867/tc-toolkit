#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILT_SO="$ROOT/simplexc/build/linux/libcompile.so"
STDLIB_SRC="$ROOT/simplexc/corpus/stdlib_prefix.si"

find_game_dir() {
    if [[ -n "${TC_GAME_DIR:-}" && -d "$TC_GAME_DIR" ]]; then
        echo "$TC_GAME_DIR"
        return 0
    fi
    local candidates=(
        "$HOME/.local/share/Steam/steamapps/common/Turing Complete"
        "$HOME/.steam/steam/steamapps/common/Turing Complete"
        "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam/steamapps/common/Turing Complete"
    )
    for d in "${candidates[@]}"; do
        if [[ -d "$d" && -f "$d/Turing Complete.x86_64" ]]; then
            echo "$d"
            return 0
        fi
    done
    echo "error: Could not locate Linux native Turing Complete directory." >&2
    echo "       Set TC_GAME_DIR=/path/to/Turing\\ Complete and retry." >&2
    exit 1
}

ensure_not_running() {
    if pgrep -f "Turing Complete.x86_64" >/dev/null 2>&1; then
        echo "error: Turing Complete is currently running. Please close the game first." >&2
        exit 1
    fi
}

cmd="${1:-status}"
GAME_DIR="$(find_game_dir)"

case "$cmd" in
    deploy)
        ensure_not_running
        if [[ ! -f "$BUILT_SO" ]]; then
            echo "error: $BUILT_SO not found. Run simplexc/tools/build_linux.sh first." >&2
            exit 1
        fi
        if [[ ! -f "$GAME_DIR/libcompile_real.so" ]]; then
            if [[ ! -f "$GAME_DIR/libcompile.so" ]]; then
                echo "error: Original $GAME_DIR/libcompile.so not found." >&2
                exit 1
            fi
            mv "$GAME_DIR/libcompile.so" "$GAME_DIR/libcompile_real.so"
            echo "Backed up original libcompile.so -> libcompile_real.so"
        fi
        cp "$BUILT_SO" "$GAME_DIR/libcompile.so"
        cp "$STDLIB_SRC" "$GAME_DIR/stdlib_prefix.si"
        if [[ ! -f "$GAME_DIR/opt.ini" ]]; then
            cat << 'EOF' > "$GAME_DIR/opt.ini"
[opt]
; compiler: ref | ours | ours_with_fallback
; Changes take effect on the next circuit compilation without restarting the game.
compiler = ours_with_fallback
stdlib = on

; host-bmi preset (uses host CPU BMI1/BMI2 instructions when supported)
division_demand = on
fold_bit_broadcasts = on
multiply_demand = on
exclusive_buses = on
decoder_dispatch = on
selection_networks = on
clustered_decoder_dispatch = on
host_bmi_codegen = on
recover_bit_lanes = off
field_dispatch = off
EOF
            echo "Created default opt.ini in $GAME_DIR"
        fi
        echo "Deployed libcompile.so to $GAME_DIR"
        ;;
    restore)
        ensure_not_running
        if [[ ! -f "$GAME_DIR/libcompile_real.so" ]]; then
            echo "Nothing to restore: $GAME_DIR/libcompile_real.so does not exist."
            exit 0
        fi
        mv -f "$GAME_DIR/libcompile_real.so" "$GAME_DIR/libcompile.so"
        echo "Restored original libcompile.so in $GAME_DIR"
        ;;
    status)
        echo "Game dir: $GAME_DIR"
        ls -lh "$GAME_DIR"/libcompile*.so "$GAME_DIR/opt.ini" "$GAME_DIR/stdlib_prefix.si" 2>/dev/null || true
        if [[ -f "$GAME_DIR/tc_simplexc.log" ]]; then
            echo "--- Last 10 lines of tc_simplexc.log ---"
            tail -n 10 "$GAME_DIR/tc_simplexc.log"
        fi
        ;;
    *)
        echo "Usage: $0 {deploy|restore|status}" >&2
        exit 1
        ;;
esac
