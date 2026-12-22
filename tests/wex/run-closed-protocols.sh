#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# The session lock and the layer shell are closed to everybody (BINT-54): without WEXCOMP_TEST_PROTOCOLS on either socket,
# and also with it when the compositor shows its picture anywhere but on a headless output.
# Usage: run-closed-protocols.sh [OUT_DIR], with WEX_CHECK_COMP_BUILD as for run.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEX_CHECK_COMP_BUILD:-$REPO_DIR/build}"
OUT_DIR="${1:-$REPO_DIR/tests/wex/output}"
mkdir -p "$OUT_DIR"
ninja -C "$BUILD_DIR"
make -C "$SCRIPT_DIR" shell-keys-client

# Ensure X11 sticky bit is set (WSLg mounts ro /tmp/.X11-unix)
umount -l /tmp/.X11-unix 2>/dev/null || true
mkdir -m 1777 -p /tmp/.X11-unix
chmod 1777 /tmp/.X11-unix || true

export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
unset WEXCOMP_TEST_PROTOCOLS DISPLAY WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d /tmp/wex-closed-XXXXXX)"
chmod 700 "$XDG_RUNTIME_DIR"
. "$SCRIPT_DIR/lib.sh"
wex_write_config
wex_start_compositor " without WEXCOMP_TEST_PROTOCOLS"

# start_other NAME SOCKET-NUMBER VARIABLE=VALUE...: another compositor beside the first; its process id goes to OTHER_PIDS
OTHER_PIDS=()
start_other() {
    local name=$1 number=$2 i
    shift 2
    env WEX_SHELL_SOCKET="wex-shell-$number" "$@" "$BUILD_DIR/labwc" -C "$CONFIG_DIR" > "$OUT_DIR/$name.log" 2>&1 &
    OTHER_PIDS+=($!)
    for i in {1..100}; do
        [ -S "$XDG_RUNTIME_DIR/wex-shell-$number" ] && [ -S "$XDG_RUNTIME_DIR/wayland-$number" ] && break
        sleep 0.1
    done
    sleep 0.5
}
# the control has the protocols open; the nested one shows its picture in a window, so the variable must not count there
start_other control 1 WEXCOMP_TEST_PROTOCOLS=1
start_other nested 2 WEXCOMP_TEST_PROTOCOLS=1 WAYLAND_DISPLAY=wayland-0 WLR_BACKENDS=wayland WLR_WL_OUTPUTS=1

run_check "Session lock and layer shell: not offered, refused by number" \
    "$SCRIPT_DIR/shell-keys-client" --hidden wex-shell-1 --socket wex-shell-0 --normal-socket wayland-0

run_check "The same with WEXCOMP_TEST_PROTOCOLS=1 and a backend that is not headless" \
    "$SCRIPT_DIR/shell-keys-client" --hidden wex-shell-1 --socket wex-shell-2 --normal-socket wayland-2
run_check "... and the log says that the variable was ignored" \
    grep -q "WEXCOMP_TEST_PROTOCOLS ignored" "$OUT_DIR/nested.log"
kill "${OTHER_PIDS[@]}" 2>/dev/null || true
wait "${OTHER_PIDS[@]}" 2>/dev/null || true

wex_finish "Closed protocols"
