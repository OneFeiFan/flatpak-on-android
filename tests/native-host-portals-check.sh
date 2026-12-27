#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "${1-}" != --private ]; then
    unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 960x720x24' bash tests/native-host-portals-check.sh --private "${1:---client}"
fi
bin="${NATIVE_DIR:-$PWD/build/native}"
tmp=$(mktemp -d)
children=()
cleanup() {
    if [[ -n ${paused:-} ]]; then kill -CONT "$paused" 2>/dev/null || :; fi
    for p in "${children[@]}"; do kill "$p" 2>/dev/null || :; done
    for p in "${children[@]}"; do wait "$p" 2>/dev/null || :; done
    rm -rf -- "$tmp"
}
trap cleanup EXIT
export FPC_HOST_CHECK="$tmp" NO_AT_BRIDGE=1 GDK_BACKEND=x11 GDK_GL=disable LIBGL_ALWAYS_SOFTWARE=1
export GIO_USE_VFS=local GTK_USE_PORTAL=0 GSETTINGS_BACKEND=memory LC_ALL=C.UTF-8 DBUS_SYSTEM_BUS_ADDRESS="unix:path=$tmp/absent"
export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/share" XDG_CACHE_HOME="$tmp/cache"
mkdir -m 700 "$HOME" "$tmp"/{run,config,share,cache,ids,files}
start_portal(){
    "$bin/flatpak-compat-portal" --work "$tmp" --file-root "$tmp/files" --app-identities "$tmp/ids" \
        --host-session-bus "$tmp/host.sock" --host-system-bus "$tmp/host.sock" &
    portal=$!
    children+=("$portal")
    gdbus wait --session --timeout 8 org.freedesktop.portal.Desktop
}
if [ "$2" = --client ]; then
    start_portal
    xml=$(gdbus introspect --session --dest org.freedesktop.portal.Desktop --object-path /org/freedesktop/portal/desktop)
    [[ "$xml" == *org.freedesktop.portal.Settings* && "$xml" != *org.freedesktop.portal.GameMode* &&
       "$xml" != *org.freedesktop.portal.Location* && "$xml" != *org.freedesktop.portal.Realtime* ]]
    echo missing_host_fallback=pass
    kill "$portal"
    wait "$portal"
    children=()
fi
dbus-daemon --session --nofork --address="unix:path=$tmp/host.sock" &
children+=("$!")
for _ in {1..60}; do if [ -S "$tmp/host.sock" ]; then break; fi; sleep .05; done
if [ "$2" = --stalled ]; then
    paused=${children[0]}
    kill -STOP "$paused"
    start_portal
    xml=$(gdbus introspect --session --dest org.freedesktop.portal.Desktop --object-path /org/freedesktop/portal/desktop)
    [[ "$xml" == *org.freedesktop.portal.Settings* && "$xml" != *org.freedesktop.portal.GameMode* &&
       "$xml" != *org.freedesktop.portal.Location* && "$xml" != *org.freedesktop.portal.Realtime* ]]
    echo stalled_host_fallback=pass
    exit 0
fi
"$bin/native-host-portals-check" --mock &
children+=("$!")
for _ in {1..60}; do if [ -e "$tmp/ready" ]; then break; fi; sleep .05; done
test -e "$tmp/ready"
start_portal
if [ "$2" = --realtime-only ]; then
    timeout 12 "$bin/native-host-portals-check" "$2"
    exit 0
fi
(
    for key in Escape alt+s; do
        window=$(timeout 14 xdotool search --sync --onlyvisible --name '^Share Linux location$' | head -1)
        xdotool windowfocus "$window"
        sleep .35
        test "$(xdotool getwindowfocus getwindowname)" = "Share Linux location"
        xdotool key --clearmodifiers "$key"
        sleep .22
    done
) &
keys=$!
children+=("$keys")
timeout 30 "$bin/native-host-portals-check" --client
wait "$keys"
