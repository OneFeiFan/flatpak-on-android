#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "${1-}" != --private ]; then
    unset WAYLAND_DISPLAY WAYLAND_SOCKET
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 960x720x24' bash tests/native-tools.sh --private
fi
export NO_AT_BRIDGE=1 GDK_BACKEND=x11 GIO_USE_VFS=local GTK_USE_PORTAL=0 GSETTINGS_BACKEND=memory LC_ALL=C.UTF-8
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
mkdir -m 700 "$HOME" "$tmp"/{run,config,share,cache,identities,app-handlers,permission-data,files}
touch "$tmp/app-handlers/org.example.Tools.desktop"
/usr/libexec/xdg-desktop-portal-gtk &
children+=("$!")
gdbus wait --session --timeout 6 org.freedesktop.impl.portal.desktop.gtk
"$bin/flatpak-compat-portal" --work "$tmp" --file-root "$tmp/files" --app-identities "$tmp/identities" --gtk-print-backend &
children+=("$!")
gdbus wait --session --timeout 8 org.freedesktop.portal.Desktop
focus(){
    win=$(timeout 6 xdotool search --sync --onlyvisible --name "^$1$" | head -1)
    xdotool windowfocus "$win"
    sleep .18
}
(
    focus 'Share Linux desktop screenshot'; xdotool key alt+s
    focus 'Pick a Linux desktop color'; xdotool mousemove --window "$win" 128 128 click 1
    focus 'Install a Linux launcher'; xdotool key alt+i
    focus 'Global shortcuts'; xdotool key alt+b
    sleep .35; xdotool key ctrl+F8
    focus 'Native Print'; xdotool key alt+c
) &
children+=("$!")
timeout 38 "$bin/desktop-tools-check" "$tmp"
wait "${children[2]}"
