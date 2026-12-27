#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "${1-}" != --private ]; then
    unset WAYLAND_DISPLAY WAYLAND_SOCKET
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 960x720x24' bash tests/native-session.sh --private
fi
export NO_AT_BRIDGE=1 GDK_BACKEND=x11 GIO_USE_VFS=local GTK_USE_PORTAL=0 GSETTINGS_BACKEND=memory
bin="${NATIVE_DIR:-$PWD/build/native}"
tmp=$(mktemp -d)
children=()
cleanup(){
    for p in "${children[@]}"; do kill "$p" 2>/dev/null || :;done
    for p in "${children[@]}"; do wait "$p" || :;done
    rm -rf -- "$tmp"
}
trap cleanup EXIT
export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/share" XDG_CACHE_HOME="$tmp/cache"
mkdir -m 700 "$HOME" "$tmp"/{run,config,share,cache,identities,audio,profile,app-activations,permission-data}
printf '{"profile":"%s/profile"}\n' "$tmp" > "$tmp/app-activations/org.example.NativeEditor.json"
XDG_DATA_HOME="$tmp/permission-data" /usr/libexec/xdg-permission-store &
children+=("$!")
dunst -config /dev/null &
children+=("$!")
for name in org.freedesktop.impl.portal.PermissionStore org.freedesktop.Notifications; do gdbus wait --session --timeout 6 "$name"; done
"$bin/flatpak-compat-portal" --work "$tmp" --app-identities "$tmp/identities" --notifications "$tmp/identities" --notification-permissions --notification-audio "$tmp/audio" --background-autostart --gtk-print-backend &
children+=("$!")
gdbus wait --session --timeout 8 org.freedesktop.portal.Desktop
"$bin/desktop-session-check" "$tmp"
