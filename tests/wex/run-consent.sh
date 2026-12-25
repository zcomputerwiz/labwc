#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# run-consent.sh: the screen and the input for the administrator's consent prompt alone (wex_exclusive_v1), with
# consent-client. As root, since the rule wants a file of root's and a group that the compositor doesn't have.
#
# The build under test reads its sysrun.conf from another place, nothing else differs from the one that ships:
#   meson setup BUILD "-Dc_args=['-DWEX_SYSRUN_CONF=\"/run/wex-consent-test/sysrun.conf\"']"
#
# Usage: run-consent.sh [OUT_DIR], with WEX_CHECK_COMP_BUILD as for run.sh; WEX_CHECK_OUTER_BUILD: another build for the
# compositor around it. The last line is PASS or FAIL. About one minute.
set -uo pipefail
# WSLg has /tmp/.X11-unix mounted read-only; a directory of our own, for this script alone
[ "${WEX_CONSENT_NS:-}" ] || WEX_CONSENT_NS=1 exec unshare --mount --propagation private bash "$0" "$@"
mkdir -p /tmp/.X11-unix && mount -t tmpfs -o mode=1777 tmpfs /tmp/.X11-unix || exit 2
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${WEX_CHECK_COMP_BUILD:-$SCRIPT_DIR/../../build}"
OUTER_DIR="${WEX_CHECK_OUTER_BUILD:-$BUILD_DIR}"
OUT_DIR="${1:-$SCRIPT_DIR/output/consent}"
GROUP=${WEX_CONSENT_GROUP:-games}
CONF_DIR=/run/wex-consent-test
[ "$(id -u)" = 0 ] || { echo "refusing to run: needs root"; exit 2; }
grep -qa "$CONF_DIR/sysrun.conf" "$BUILD_DIR/labwc" || { echo "refusing to run: $BUILD_DIR/labwc is not a build for this test (see above)"; exit 2; }
[ ! -e "$CONF_DIR" ] || { echo "refusing to run: $CONF_DIR exists (another run?)"; exit 2; }
make -s -C "$SCRIPT_DIR" consent-client || exit 2
mkdir -p "$OUT_DIR"

R=$(mktemp -d /tmp/wex-consent-XXXXXX); chmod 755 "$R"
PIDS=()
finish() {
    kill "${PIDS[@]}" 2>/dev/null; wait 2>/dev/null
    rm -f "$CONF_DIR/sysrun.conf" "$CONF_DIR/binding"; rmdir "$CONF_DIR" 2>/dev/null
    rm -rf "${R:?}"
}
trap finish EXIT

# config DIR KEYBINDS: with one key binding labwc has none of its defaults
config() {
    mkdir -p "$1"
    printf '<?xml version="1.0"?>\n<labwc_config>\n<core><decoration>none</decoration></core>\n<placement><policy>center</policy></placement>\n<keyboard>%s</keyboard>\n</labwc_config>\n' "$2" >"$1/rc.xml"
}
config "$R/outer-cfg" '<keybind key="F24"><action name="None"/></keybind>'
config "$R/inner-cfg" "<keybind key=\"F9\"><action name=\"Execute\" command=\"touch $CONF_DIR/binding\"/></keybind>"

# start NAME BUILD CONFIG ENV...: a compositor with a runtime directory of its own
start() {
    local name=$1 build=$2 config=$3 i; shift 3
    mkdir -m 700 "$R/$name"
    env -u DISPLAY -u WAYLAND_DISPLAY WLR_RENDERER="${WLR_RENDERER:-pixman}" WLR_RENDERER_ALLOW_SOFTWARE=1 XDG_RUNTIME_DIR="$R/$name" \
        WEX_SHELL_SOCKET=wex-shell-0 "$@" "$build/labwc" -d -C "$config" >"$OUT_DIR/$name.log" 2>&1 &
    PIDS+=($!)
    for i in $(seq 60); do [ -S "$R/$name/wayland-0" ] && [ -S "$R/$name/wex-shell-0" ] && break; sleep 0.1; done
    [ -S "$R/$name/wex-shell-0" ] || { echo "FAIL $name does not start"; tail -5 "$OUT_DIR/$name.log"; exit 1; }
    sleep 0.5
}
RC=0
# client TITLE SESSION ARGS...
client() {
    local title=$1 session=$2; shift 2
    echo "== $title"
    timeout 100 "$SCRIPT_DIR/consent-client" --group "$GROUP" --socket "$R/$session/wex-shell-0" --normal-socket "$R/$session/wayland-0" "$@"
    local rc=$?; [ $rc = 0 ] || { RC=1; echo "== $title: rc $rc"; }
}

start layers "$BUILD_DIR" "$R/outer-cfg" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WEXCOMP_TEST_PROTOCOLS=1
client "who may hold the screen" layers --who
client "a layer surface and the lock screen" layers --layers

start outer "$OUTER_DIR" "$R/outer-cfg" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1
XDG_RUNTIME_DIR="$R/outer" WAYLAND_DISPLAY=wex-shell-0 wlr-randr --output HEADLESS-1 --custom-mode 1280x800 || true
start inner "$BUILD_DIR" "$R/inner-cfg" WLR_BACKENDS=wayland WAYLAND_DISPLAY="$R/outer/wayland-0"
client "input" inner --input "$R/outer/wayland-0"

for name in layers inner; do
    if grep -n "taken away\|Assert\|assert" "$OUT_DIR/$name.log"; then echo "FAILED in $name's log"; RC=1; fi
done
for pid in "${PIDS[@]}"; do kill -0 "$pid" 2>/dev/null || { echo "FAILED a compositor is gone"; RC=1; }; done
[ $RC = 0 ] && echo "PASS consent" || echo "FAIL consent"
exit $RC
