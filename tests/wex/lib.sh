# SPDX-License-Identifier: GPL-2.0-only
#
# Shared by run.sh, run-effects.sh and run-blur.sh: the labwc configuration, starting and stopping the headless
# compositor, the per-run counters and run_check. Source it after setting SCRIPT_DIR, BUILD_DIR and OUT_DIR and
# exporting XDG_RUNTIME_DIR, WLR_* and the sockets; it uses COMPOSITOR_PID and CONFIG_DIR as globals.

# wex_write_config [xdisplay]: rc.xml, and with "xdisplay" an autostart that records the compositor's X display (the
# autostart runs with the compositor's DISPLAY) for the XWayland checks
wex_write_config() {
    CONFIG_DIR="$XDG_RUNTIME_DIR/labwc-cfg"
    mkdir -p "$CONFIG_DIR"
    cat << 'EOF2' > "$CONFIG_DIR/rc.xml"
<?xml version="1.0"?>
<labwc_config>
  <core>
    <decoration>none</decoration>
  </core>
  <placement>
    <policy>center</policy>
  </placement>
</labwc_config>
EOF2
    if [ "${1:-}" = xdisplay ]; then
        cat << EOF2 > "$CONFIG_DIR/autostart"
echo "\$DISPLAY" > "$XDG_RUNTIME_DIR/xdisplay"
EOF2
    fi
}

wex_cleanup() {
    echo "Stopping compositor (PID $COMPOSITOR_PID)..."
    kill "$COMPOSITOR_PID" 2>/dev/null || true
    wait "$COMPOSITOR_PID" 2>/dev/null || true
    cp "$XDG_RUNTIME_DIR/labwc.log" "$OUT_DIR/compositor.log"
    rm -rf "$XDG_RUNTIME_DIR"
}

# wex_start_compositor DESCRIPTION: start labwc, wait for both sockets, set the output to 1280x800 (output management
# is for the private socket only; skipped when wlr-randr is missing)
wex_start_compositor() {
    echo "Starting labwc compositor in headless mode (1280x800)$1..."
    "$BUILD_DIR/labwc" -C "$CONFIG_DIR" > "$XDG_RUNTIME_DIR/labwc.log" 2>&1 &
    COMPOSITOR_PID=$!
    trap wex_cleanup EXIT

    local ready=0 i
    for i in {1..50}; do
        if [ -S "$XDG_RUNTIME_DIR/wayland-0" ] && [ -S "$XDG_RUNTIME_DIR/wex-shell-0" ]; then
            ready=1
            break
        fi
        sleep 0.1
    done
    if [ "$ready" -ne 1 ]; then
        echo "ERROR: Compositor sockets failed to appear in $XDG_RUNTIME_DIR!"
        cat "$XDG_RUNTIME_DIR/labwc.log"
        exit 1
    fi
    echo "Compositor is ready. Sockets: wayland-0 and wex-shell-0 active."
    sleep 0.5

    if command -v wlr-randr >/dev/null 2>&1; then
        WAYLAND_DISPLAY=wex-shell-0 wlr-randr --output HEADLESS-1 --custom-mode 1280x800 || true
    fi
    sleep 0.5
    TESTS_PASSED=0
    TESTS_FAILED=0
    FAILED_CHECKS=()
}

run_check() {
    local name="$1"
    shift
    echo "----------------------------------------------------------"
    echo " Running test: $name"
    echo "----------------------------------------------------------"
    # A check of a screenshot that was never written (the test that makes it failed first) says so, one failure
    # shown as one (B301), instead of the picture reader raising FileNotFoundError.
    local arg
    for arg in "$@"; do
        case "$arg" in
        *.png)
            if [ ! -e "$arg" ]; then
                echo "no screenshot: ${LAST_FAILED:-the test that writes it} failed first ($arg)"
                echo " [FAIL] $name"
                TESTS_FAILED=$((TESTS_FAILED + 1))
                FAILED_CHECKS+=("$name")
                if [ "${WEX_STOP_ON_FAIL:-0}" = 1 ]; then exit 1; fi
                return 0
            fi
            ;;
        esac
    done
    if "$@"; then
        echo " [PASS] $name"
        TESTS_PASSED=$((TESTS_PASSED + 1))
    else
        echo " [FAIL] $name"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        FAILED_CHECKS+=("$name")
        case "$*" in
        *verify.py*) ;;
        *) LAST_FAILED="$name" ;;
        esac
        # a failure no longer hides the checks after it; WEX_STOP_ON_FAIL=1 gives the old stop at the first one
        if [ "${WEX_STOP_ON_FAIL:-0}" = 1 ]; then exit 1; fi
    fi
}

# wex_finish TITLE: the summary every runner ends with; a failed check makes the run fail, after all of them ran
wex_finish() {
    local total=$((TESTS_PASSED + TESTS_FAILED)) n
    echo "=========================================================="
    if [ "$TESTS_FAILED" -eq 0 ]; then
        echo " $1: ALL TESTS PASSED SUCCESSFULLY ($TESTS_PASSED/$total)"
    else
        echo " $1: $TESTS_FAILED of $total FAILED:"
        for n in "${FAILED_CHECKS[@]}"; do echo "   - $n"; done
    fi
    echo " Screenshots saved in: $OUT_DIR"
    echo "=========================================================="
    [ "$TESTS_FAILED" -eq 0 ]
}
