#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# B423: a screen that refuses frames or loses the signal of one goes on by itself, and the log names it, and a window that
# is not shown: see src/frame-watch.c and frame-fault-preload.c. About 40 seconds, pixman.
# WEX_CHECK_COMP_BUILD: the build directory. The last line is PASS or FAIL.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEX_CHECK_COMP_BUILD:-$REPO_DIR/build}"
OUT_DIR="${1:-$REPO_DIR/tests/wex/output-frame-watch}"
mkdir -p "$OUT_DIR"
{ cc -Wall -Wextra -O2 -shared -fPIC -DWLR_USE_UNSTABLE -o "$OUT_DIR/frame-fault-preload.so" "$SCRIPT_DIR/frame-fault-preload.c" \
        $(pkg-config --cflags wlroots-0.18) -ldl &&
    cc -Wall -Wextra -O2 -o "$OUT_DIR/late-pair-client" "$SCRIPT_DIR/late-pair-client.c" -lxcb; } >"$OUT_DIR/make.log" 2>&1 ||
    { tail -n 20 "$OUT_DIR/make.log"; echo "FAIL frame watch: the client does not build"; exit 2; }

export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
export WEX_SHELL_SOCKET=wex-shell-0 WEX_FRAME_TRACE=all
unset DISPLAY WAYLAND_DISPLAY
XDG_RUNTIME_DIR="$(mktemp -d /tmp/wex-frame-watch-XXXXXX)"; export XDG_RUNTIME_DIR
mkdir -p "$XDG_RUNTIME_DIR/cfg"
echo '<?xml version="1.0"?><labwc_config><core><decoration>none</decoration></core></labwc_config>' >"$XDG_RUNTIME_DIR/cfg/rc.xml"
echo "echo \"\$DISPLAY\" >'$XDG_RUNTIME_DIR/display'" >"$XDG_RUNTIME_DIR/cfg/autostart"
LOG="$OUT_DIR/compositor.log"
LD_PRELOAD="$OUT_DIR/frame-fault-preload.so" "$BUILD_DIR/labwc" -V -C "$XDG_RUNTIME_DIR/cfg" >"$LOG" 2>&1 &
comp=$!
trap 'kill "$comp" 2>/dev/null || true; wait "$comp" 2>/dev/null || true; rm -rf "${XDG_RUNTIME_DIR:?}"' EXIT
for _ in {1..50}; do [ ! -s "$XDG_RUNTIME_DIR/display" ] || break; sleep 0.1; done
DISPLAY=$(cat "$XDG_RUNTIME_DIR/display"); export DISPLAY
rc=0
ok() { echo "ok   $*"; }
bad() { rc=1; echo "FAIL $*"; }
window() { "$OUT_DIR/late-pair-client" "$@" & }
# shown NAME COLOR: grim asks for a frame itself, so the log has to show one before
shown() {
    timeout 5 env WAYLAND_DISPLAY=wex-shell-0 grim -t ppm "$OUT_DIR/$1.ppm" || { bad "$1: no picture of the screen can be had"; return; }
    [ "$(convert "$OUT_DIR/$1.ppm" -fill black +opaque "#$2" -fill white -opaque "#$2" -format '%[fx:round(mean*w*h)]' info:)" -gt 1000 ] &&
        ok "$1: the window is on the screen" || bad "$1: the window is not on the screen"
}
frames() { grep -c "commit event with a buffer" "$LOG" || true; }
said() { grep -q "$2" "$LOG" && ok "$1: the log says so" || bad "$1: the log does not say \"$2\""; }

window ff0000 40 40; sleep 7
shown "in order" ff0000
grep -q "ERROR.*\(frame\|not shown\)" "$LOG" && bad "in order: the log names a fault" || ok "in order: nothing in the log"

touch "$XDG_RUNTIME_DIR/refuse"; before=$(frames)
window 00ff00 300 40; sleep 2; [ "$(frames)" = "$before" ] || bad "refused: a frame came through (the step proves nothing)"
rm "$XDG_RUNTIME_DIR/refuse"; sleep 1.5
[ "$(frames)" -gt "$before" ] && ok "refused: a frame comes by itself" || bad "refused: no frame comes any more"
said refused "the screen refused a frame"; said "taken again" "a frame is taken again"
shown refused 00ff00

touch "$XDG_RUNTIME_DIR/lost"; window 0000ff 40 300; sleep 0.5
[ ! -e "$XDG_RUNTIME_DIR/lost" ] || bad "lost: no frame was made (the step proves nothing)"
before=$(frames); window ff00ff 300 300; sleep 1; [ "$(frames)" = "$before" ] || bad "lost: a frame came through (the step proves nothing)"
sleep 3
[ "$(frames)" -gt "$before" ] && ok "lost signal: the frames go on by themselves" || bad "lost signal: no frame comes any more"
said "lost signal" "the signal of the last one is missing"
shown "lost signal" ff00ff

touch "$XDG_RUNTIME_DIR/unmapped"; window 00ffff 500 100 usual; sleep 6.5
[ ! -e "$XDG_RUNTIME_DIR/unmapped" ] || bad "not shown: the window was not held back (the step proves nothing)"
said "not shown" "a window is not shown 5 s after its start: it has a picture and is not mapped"

touch "$XDG_RUNTIME_DIR/flicker"; lines=$(grep -c ERROR "$LOG"); frames=$(frames)
for ((i = 0; i < 40; i++)); do window ffffff $((i * 10)) 400; sleep 0.05; done; sleep 1
rm "$XDG_RUNTIME_DIR/flicker"; frames=$(($(frames) - frames)); lines=$(($(grep -c ERROR "$LOG") - lines))
[ "$frames" -ge 10 ] || bad "every second frame refused: only $frames frames (the step proves nothing)"
[ "$lines" -le 2 ] && ok "every second frame refused: $lines lines in the log for $frames frames" || bad "every second frame refused: $lines lines in the log"
grep -q "late pair" "$LOG" && bad "the log names the title of a window" || ok "no title of a window in the log"

[ "$rc" = 0 ] && echo "PASS frame watch" || echo "FAIL frame watch"
exit "$rc"
