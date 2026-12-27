#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# B423: an X11 window whose surface has its first picture before the compositor learns whose surface it is, is shown all
# the same, and at the same place: see late-pair-preload.c and late-pair-client.c. About 20 seconds, pixman.
# WEX_CHECK_COMP_BUILD: the build directory. The last line is PASS or FAIL.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEX_CHECK_COMP_BUILD:-$REPO_DIR/build}"
OUT_DIR="${1:-$REPO_DIR/tests/wex/output-late-pair}"
mkdir -p "$OUT_DIR"
{ cc -Wall -Wextra -O2 -shared -fPIC -o "$OUT_DIR/late-pair-preload.so" "$SCRIPT_DIR/late-pair-preload.c" -lxcb -lwayland-server -ldl &&
    cc -Wall -Wextra -O2 -o "$OUT_DIR/late-pair-client" "$SCRIPT_DIR/late-pair-client.c" -lxcb; } >"$OUT_DIR/make.log" 2>&1 ||
    { tail -n 20 "$OUT_DIR/make.log"; echo "FAIL late pair: the client does not build"; exit 2; }

export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
export WEX_SHELL_SOCKET=wex-shell-0
unset DISPLAY WAYLAND_DISPLAY
rc=0
count() { convert "$OUT_DIR/$1.ppm" -fill black +opaque "#$2" -fill white -opaque "#$2" -format '%[fx:round(mean*w*h)]' info: || echo 0; }
# round NAME [PRELOAD]
round() {
    local name=$1 preload=${2:-} comp i got
    XDG_RUNTIME_DIR="$(mktemp -d /tmp/wex-late-pair-XXXXXX)"; export XDG_RUNTIME_DIR
    mkdir -p "$XDG_RUNTIME_DIR/cfg"
    echo '<?xml version="1.0"?><labwc_config><core><decoration>none</decoration></core></labwc_config>' >"$XDG_RUNTIME_DIR/cfg/rc.xml"
    LD_PRELOAD=$preload "$BUILD_DIR/labwc" -C "$XDG_RUNTIME_DIR/cfg" -S "env -u LD_PRELOAD $OUT_DIR/late-pair-client" >"$OUT_DIR/$name.log" 2>&1 &
    comp=$!
    for i in {1..50}; do [ ! -S "$XDG_RUNTIME_DIR/wex-shell-0" ] || break; sleep 0.1; done
    sleep "${WAIT:-8}"
    WAYLAND_DISPLAY=wex-shell-0 grim -t ppm "$OUT_DIR/$name.ppm" || true
    got="$(count "$name" ff0000) $(count "$name" 00ff00) $(count "$name" 0000ff) $(count "$name" ffff00) $(count "$name" ff8000) $(count "$name" 00ffff)"
    if [ "$got" = "30000 10800 3000 0 2800 9000" ]; then echo "ok   $name: every window is shown, and none that has gone"
    else rc=1; echo "FAIL $name: pixels of the window, the menu, the one shown again, those that have gone, the two that change sides: $got, not 30000 10800 3000 0 2800 9000"; fi
    kill -0 "$comp" 2>/dev/null || { rc=1; echo "FAIL $name: the compositor has ended"; }
    if [ -n "$preload" ] && [ "$(grep -c "late-pair: held back" "$OUT_DIR/$name.log")" -lt 2 ]; then
        rc=1; echo "FAIL $name: the messages were not held back (the round proves nothing)"
    fi
    kill "$comp" 2>/dev/null || true; wait "$comp" 2>/dev/null || true
    rm -rf "${XDG_RUNTIME_DIR:?}"
}
round usual
round late "$OUT_DIR/late-pair-preload.so"
if cmp -s "$OUT_DIR/usual.ppm" "$OUT_DIR/late.ppm"; then echo "ok   both pictures are the same"
else rc=1; echo "FAIL the two pictures differ (places or sizes)"; fi
[ "$rc" = 0 ] && echo "PASS late pair" || echo "FAIL late pair"
exit "$rc"
