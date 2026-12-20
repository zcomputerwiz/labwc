#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# BINT-27: the scale a window with a corner radius gets at the edge of an output, moved between outputs of different scale
# (scale-edge-client.c). HEADLESS-1 100% at 0,0 and HEADLESS-2 150% at 1280,0 (side by side). Pixman renderer as run-effects.sh.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEX_CHECK_COMP_BUILD:-$REPO_DIR/build}"
OUT_DIR="${1:-$REPO_DIR/tests/wex/output-scale-edge}"
mkdir -p "$OUT_DIR"
modprobe vgem 2>/dev/null || true
umount -l /tmp/.X11-unix 2>/dev/null || true
mkdir -m 1777 -p /tmp/.X11-unix
chmod 1777 /tmp/.X11-unix || true

if [ ! -d "$BUILD_DIR" ]; then meson setup "$BUILD_DIR" "$REPO_DIR" -Dman-pages=disabled; fi
ninja -C "$BUILD_DIR"
make -C "$SCRIPT_DIR" wex-window-v1-client-protocol.h wex-window-v1-protocol.c
make -C "$SCRIPT_DIR"

export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2
export WAYLAND_DISPLAY=wayland-0 WEX_SHELL_SOCKET=wex-shell-0
export XDG_RUNTIME_DIR="$(mktemp -d /tmp/wex-scale-edge-XXXXXX)"
chmod 700 "$XDG_RUNTIME_DIR"
mkdir -p "$XDG_RUNTIME_DIR/cfg"
cat << 'XML' > "$XDG_RUNTIME_DIR/cfg/rc.xml"
<?xml version="1.0"?>
<labwc_config>
  <core><decoration>none</decoration></core>
  <placement><policy>center</policy></placement>
</labwc_config>
XML
"$BUILD_DIR/labwc" -d -C "$XDG_RUNTIME_DIR/cfg" > "$OUT_DIR/compositor.log" 2>&1 &
comp=$!
trap 'kill "$comp" 2>/dev/null || true; wait "$comp" 2>/dev/null || true; rm -rf "$XDG_RUNTIME_DIR"' EXIT
for i in {1..50}; do [ -S "$XDG_RUNTIME_DIR/wayland-0" ] && [ -S "$XDG_RUNTIME_DIR/wex-shell-0" ] && break; sleep 0.1; done
sleep 0.5
WAYLAND_DISPLAY=wex-shell-0 wlr-randr --output HEADLESS-1 --custom-mode 1280x800 --pos 0,0 --scale 1 \
    --output HEADLESS-2 --custom-mode 1280x800 --pos 1280,0 --scale 1.5 || true
sleep 0.5
WAYLAND_DISPLAY=wex-shell-0 wlr-randr | grep -v '^    ' | head -20 | tee "$OUT_DIR/outputs.txt"
WAYLAND_DISPLAY=wex-shell-0 wlr-randr | grep -i 'position\|scale\|^[A-Z]' | tee -a "$OUT_DIR/outputs.txt"
rc=0
"$SCRIPT_DIR/scale-edge-client" --socket wex-shell-0 > "$OUT_DIR/client.log" 2>&1 || rc=1
cat "$OUT_DIR/client.log"
# the test is on the corner-piece path: the compositor made the pieces (and a voter) for the window
if grep -q "wex-window: [0-9]* corner pieces, the voter is piece" "$OUT_DIR/compositor.log"; then
    echo " [PASS] the window had corner pieces and a voter"
else
    echo " [FAIL] no corner pieces were made: the test did not cover the piece path"; rc=1
fi
# and the voter spoke for the surface at both scales (the window's own scene surface is disabled: it is not what moved the scale)
for s in 1.00 1.50; do
    if grep -q "wex-surface: voter scale $s" "$OUT_DIR/compositor.log"; then echo " [PASS] the voter sent the surface scale $s"
    else echo " [FAIL] the voter never sent scale $s"; rc=1; fi
done
[ $rc = 0 ] && echo " Scale edge checks: ALL TESTS PASSED SUCCESSFULLY" || echo " Scale edge checks: FAILED"
exit $rc
