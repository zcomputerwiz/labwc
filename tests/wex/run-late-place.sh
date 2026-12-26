#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# BINT-123: a place of an earlier step of a drag that a client sends back: see late-place-client.c. A few seconds, pixman.
# WEX_CHECK_COMP_BUILD: the build directory. The last line is PASS or FAIL.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD_DIR="${WEX_CHECK_COMP_BUILD:-$REPO_DIR/build}"
OUT_DIR="${1:-$REPO_DIR/tests/wex/output-late-place}"
mkdir -p "$OUT_DIR"
make -C "$SCRIPT_DIR" late-place-client >"$OUT_DIR/make.log" 2>&1 || { tail -n 20 "$OUT_DIR/make.log"; echo "FAIL late place: the client does not build"; exit 2; }

export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
export WEX_SHELL_SOCKET=wex-shell-0
XDG_RUNTIME_DIR="$(mktemp -d /tmp/wex-late-place-XXXXXX)"; export XDG_RUNTIME_DIR
mkdir -p "$XDG_RUNTIME_DIR/cfg"
echo '<?xml version="1.0"?><labwc_config><core><decoration>none</decoration></core></labwc_config>' >"$XDG_RUNTIME_DIR/cfg/rc.xml"
"$BUILD_DIR/labwc" -d -C "$XDG_RUNTIME_DIR/cfg" >"$OUT_DIR/compositor.log" 2>&1 &
comp=$!
trap 'kill "$comp" 2>/dev/null || true; wait "$comp" 2>/dev/null || true; rm -rf "${XDG_RUNTIME_DIR:?}"' EXIT
for _ in {1..50}; do [ -S "$XDG_RUNTIME_DIR/wex-shell-0" ] && break; sleep 0.1; done
sleep 0.3
export WAYLAND_DISPLAY=wex-shell-0
wlr-randr --output HEADLESS-1 --custom-mode 1280x800@60Hz
sleep 0.3
"$SCRIPT_DIR/late-place-client" wex-shell-0
