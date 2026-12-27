#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "${1-}" != --isolated ]; then
    unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 960x720x24' bash tests/native-extra-check.sh --isolated "${1:---client}"
fi
bin="${NATIVE_DIR:-$PWD/build/native}"
tmp=$(mktemp -d)
children=()
cleanup() {
    for p in "${children[@]}"; do kill "$p" 2>/dev/null || :; done
    for p in "${children[@]}"; do wait "$p" 2>/dev/null || :; done
    rm -rf -- "$tmp"
}
trap cleanup EXIT
export GDK_GL=disable LIBGL_ALWAYS_SOFTWARE=1
export FPC_EXTRA_TEST="$tmp" NO_AT_BRIDGE=1 GDK_BACKEND=x11 GIO_USE_VFS=local GTK_USE_PORTAL=0 GSETTINGS_BACKEND=memory LC_ALL=C.UTF-8
export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS" GIO_USE_MEMORY_MONITOR=dbus
export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/share" XDG_CACHE_HOME="$tmp/cache"
mkdir -m 700 "$HOME" "$tmp"/{run,config,share,cache,identities,app-handlers,permission-data,files,share/applications}
ln -s "$bin/native-extra-check" "$tmp/mock-email"
cat > "$tmp/share/applications/org.example.TestMail.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Mock
Exec=$tmp/mock-email %u
MimeType=x-scheme-handler/mailto;
EOF
printf '[Default Applications]\nx-scheme-handler/mailto=org.example.TestMail.desktop;\n' > "$tmp/config/mimeapps.list"
export XDG_CONFIG_DIRS="$tmp/config"
export XDG_DATA_DIRS="$tmp/share"
"$bin/flatpak-compat-portal" --work "$tmp" --file-root "$tmp/files" --app-identities "$tmp/identities" \
    --input-capture-backend org.freedesktop.impl.portal.desktop.test &
children+=("$!")
gdbus wait --session --timeout 6 org.freedesktop.portal.Desktop
capture_visible(){
    gdbus introspect --session --dest org.freedesktop.portal.Desktop --object-path /org/freedesktop/portal/desktop |
         grep 'interface org.freedesktop.portal.InputCapture' >/dev/null
}
if capture_visible; then echo "Unbacked input capture" >&2; exit 1; fi
for fixture in --no-eis --app-backend; do
    "$bin/native-extra-check" "$fixture" &
    fake=$!
    children+=("$fake")
    gdbus wait --session --timeout 6 org.freedesktop.impl.portal.desktop.test
    if capture_visible; then echo "Invalid backend accepted" >&2; exit 1; fi
    gdbus call --session --dest org.freedesktop.impl.portal.desktop.test --object-path /org/freedesktop/portal/desktop \
        --method org.freedesktop.impl.portal.InputCapture.Offline >/dev/null
    wait "$fake"
    children=("${children[0]}")
done
"$bin/native-extra-check" --backend &
children+=("$!")
gdbus wait --session --timeout 6 org.freedesktop.impl.portal.desktop.test
for _ in {1..40}; do if capture_visible; then break; fi; sleep .1; done
capture_visible
key(){
    local window
    window=$(timeout 8 xdotool search --sync --onlyvisible --name "^$1$" | head -1)
    xdotool windowfocus "$window"
    sleep .4
    test "$(xdotool getwindowfocus getwindowname)" = "$1"
    xdotool key --clearmodifiers "$2"
    sleep .25
}
(
    if [ "$2" != --input-only ]; then
        key 'Share Linux account' alt+s
        key 'Share Linux account' Escape
        key 'Compose Linux email' alt+o
        key 'Set Linux wallpaper' alt+s
    fi
    key 'Authorize Linux input capture' Escape
    key 'Authorize Linux input capture' alt+a
) &
children+=("$!")
timeout 32 "$bin/native-extra-check" "$2"
wait "${children[2]}"
if capture_visible; then echo "Input capture survived backend loss" >&2; exit 1; fi
