#!/usr/bin/env bash
# Dry run by default. Explicit --live or --offline performs a Flatpak check
# in a private Xvfb session using a pre-existing test installation.
set -euo pipefail
cd "$(dirname "$0")/.."
bin=$(realpath "$NATIVE_DIR")
check="$bin/native-gpu-check"
if [[ $# == 0 ]]; then
    exec "$check" "$bin"
fi
case "$1" in
    --live|--offline) unset WAYLAND_DISPLAY WAYLAND_SOCKET; exec xvfb-run -a bash "$0" --private "$1" ;;
    --private) shift ;;
    *) exit 2 ;;
esac
[[ "$1" == --live || "$1" == --offline ]] || exit 2
repo=$(realpath "$FPC_TEST_FLATPAK_DIR")
app="$FPC_TEST_FLATPAK_ID"
test -d "$repo/app/$app/current/active"
proot=$(command -v "$PROOT")
umask 077
ulimit -c 0
dir=$(mktemp -d /tmp/fpc-virgl.XXXXXXXX)
w="$dir/work"
cleanup() {
    if [[ -n "$broker" ]]; then
        kill "$broker" 2>/dev/null || true
        wait "$broker" || true
    fi
    if (( status != 0 )); then
        tail -n 12 "$dir"/{broker,desktop}.log 2>/dev/null || true
    fi
    rm -rf -- "$dir"
}
broker=
trap 'status=$?; cleanup' EXIT
mkdir -p "$w"/{broker,run,installed/{cache,home,share,config}}
cp "$bin"/{bwrap-shim,guest-exec} "$w/broker"
ln -s "$repo" "$w/installed/flatpak"
if [[ "$1" == --live ]]; then
    server=$(realpath "$VTEST_SOCKET_NAME")
else
    server="$dir/offline"
    "$check" --stale "$server"
fi
unset VTEST_SOCKET_NAME GALLIUM_DRIVER LIBGL_ALWAYS_SOFTWARE
"$check" --stage "$server" "$bin" "$w"
sources=()
for path in "$dir" "$repo" /etc /etc/resolv.conf /usr /lib /lib64 /sys /proc /dev/null \
            /tmp/.X11-unix /var/lib/dbus/machine-id /var/cache/fontconfig; do
    if [[ -e "$path" ]]; then sources+=(--allow-source "$path"); fi
done
export XDG_RUNTIME_DIR="$w/run" FLATPAK_BWRAP="$w/broker/bwrap-shim"
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent
"$bin/flatpak-compat-broker" --socket "$w/broker/broker.sock" --guest-exec "$w/broker/guest-exec" \
    --proot "$proot" --virgl-socket "$server" --map-source /run/systemd/journal/socket /dev/null \
    --map-source /run/systemd/journal/stdout /dev/null "${sources[@]}" >"$dir/broker.log" 2>&1 &
broker=$!
for _ in {1..50}; do
    if [[ -S "$w/broker/broker.sock" ]]; then break; fi
    sleep .1
done
test -S "$w/broker/broker.sock"
timeout -k 1 35 "$bin/flatpak-compat-desktop" --work "$w" start-record "$app" "$w/installed" gpu \
    /usr/bin/flatpak run --user --sandbox --socket=x11 --no-session-bus --no-a11y-bus \
    --no-documents-portal --env=LIBGL_ALWAYS_SOFTWARE=1 --command=/usr/bin/env "$app" \
    >"$dir/app.env" 2>"$dir/desktop.log"
grep '^FlatpakGraphics ' "$dir/desktop.log"
if [[ "$1" == --live ]]; then
    grep -q 'backend=virgl virgl_renderer=' "$dir/desktop.log"
    grep -qx 'GALLIUM_DRIVER=virpipe' "$dir/app.env"
    grep -Fxq "VTEST_SOCKET_NAME=$w/run/virgl/vtest" "$dir/app.env"
else
    grep -q 'backend=software reason=runtime-probe' "$dir/desktop.log"
    grep -qx 'LIBGL_ALWAYS_SOFTWARE=1' "$dir/app.env"
    if grep -qE '^(GALLIUM_DRIVER=virpipe|VTEST_SOCKET_NAME=)' "$dir/app.env"; then exit 1; fi
fi
echo "VirGL $1 runtime check passed"
