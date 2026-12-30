#!/bin/bash
# Run inside an isolated Xvfb and D-Bus session. No host associations are changed.
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "${1-}" != --private ]; then
    unset WAYLAND_DISPLAY WAYLAND_SOCKET
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 960x720x24' bash tests/native-desktop.sh --private
fi
export NO_AT_BRIDGE=1 GDK_BACKEND=x11 GIO_USE_VFS=local GTK_USE_PORTAL=0 GSETTINGS_BACKEND=memory
bin="${NATIVE_DIR:-$PWD/build/native}"
desktop="$bin/flatpak-compat-desktop"
portal="$bin/flatpak-compat-portal"
probe="$bin/desktop-file-check"
original="${FLATPAK_USER_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/flatpak}"
tmp=$(mktemp -d)
cleanup() {
    if [ -n "${pid:-}" ]; then kill "$pid" 2>/dev/null || :; wait "$pid" || :; fi
    rm -rf -- "$tmp"
}
trap cleanup EXIT
export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/share" XDG_CACHE_HOME="$tmp/cache"
export XDG_CONFIG_DIRS="$tmp/empty" XDG_DATA_DIRS="$tmp/data" TRACE="$tmp/trace"
mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$XDG_DATA_HOME" "$XDG_RUNTIME_DIR" "$tmp/data" "$tmp/empty" "$tmp/linux-files"
chmod 700 "$tmp/run"
ln -s /usr/share/mime "$tmp/data/mime"
ln -s /usr/share/icons "$tmp/data/icons"
ln -s /usr/share/glib-2.0 "$tmp/data/glib-2.0"
d() { "$desktop" --work "$tmp" "$@"; }
id=org.example.NativeEditor
app="$tmp/profile/flatpak/app/$id/current/active"
exported="$app/export/share"
mkdir -p "$app/files" "$exported/applications" "$exported/icons/hicolor/48x48/apps" "$tmp/profile/home"
cat >"$exported/applications/$id.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Native & Editor
Exec=/usr/bin/flatpak run --command=editor --file-forwarding $id @@u %U @@
DBusActivatable=true
Icon=$id
MimeType=text/plain;x-scheme-handler/fpctest;
EOF
echo '<svg xmlns="http://www.w3.org/2000/svg" width="48" height="48"><rect width="48" height="48" fill="#3584e4"/></svg>' > "$exported/icons/hicolor/48x48/apps/$id.svg"
cp "$exported/applications/$id.desktop" "$exported/applications/$id-hidden.desktop"
echo NoDisplay=true >>"$exported/applications/$id-hidden.desktop"
cat >"$tmp/sink" <<'EOF'
#!/bin/sh
printf '%s\n' "profile=$FLATPAK_USER_DIR" "$@" "end" >>"$TRACE"
EOF
chmod 700 "$tmp/sink"
mkdir -p "$tmp/real" "$tmp/document-copies" "$tmp/desktop-files"
ln -s "$original" "$tmp/real/flatpak"
d prepare "$tmp/profile $tmp/real" "$tmp/sink" run --user
d refresh
d menu > "$tmp/menu"
grep -Fq 'Native &amp; Editor' "$tmp/menu"
! grep -Fq "$id-hidden" "$tmp/menu"
grep -q "flatpak-compat-desktop" "$tmp/catalog/menu.xml"
test -e "$tmp/share/icons/hicolor/48x48/apps/$id.svg"
if [ -d "$original/app/org.gimp.GIMP/current/active" ]; then
    grep -q 'org.gimp.GIMP.desktop' "$tmp/menu"
    test -s "$tmp/share/icons/hicolor/48x48/apps/org.gimp.GIMP.png"
    grep -Fq -- '--command=gimp' "$tmp/app-handlers/org.gimp.GIMP.desktop"
    echo real_gimp_export=pass
fi
if [ -d "$original/app/org.chromium.Chromium/current/active" ]; then
    grep -q 'org.chromium.Chromium.desktop' "$tmp/menu"
    echo real_chromium_export=pass
fi
d menu-launch "$id.desktop"
grep -Fxq "profile=$tmp/profile/flatpak" "$TRACE"
grep -Fxq -- "--command=editor" "$TRACE"
echo menu_icon_profile=pass
testfile="$tmp/linux-files/选择 & 100%.txt"
echo test > "$testfile"
echo private > "$tmp/outside.txt"
ln -s "$tmp/outside.txt" "$tmp/linux-files/escape.txt"
for item in "$tmp/linux-files/escape.txt" "$tmp/outside.txt" file://remote/foo https://example.invalid; do
    if d open "$id.desktop" "$item" 2>/dev/null; then exit 1; fi
done
report=$(gio mime text/plain)
grep -Fq "$id.desktop" <<<"$report"
gio mime text/plain "$id.desktop" >/dev/null
gio mime x-scheme-handler/fpctest "$id.desktop" >/dev/null
wait_trace() {
    for ((i=0;i<60;i++)); do
        if grep -Fxq -- "$1" "$TRACE"; then return; fi
        sleep .1
    done
    cat "$TRACE"; return 1
}
test "$(d handoff-open /usr/bin/gio open "$testfile")" = open-status=0
if d handoff-open /usr/bin/gio open >"$tmp/status" 2>"$tmp/opener-error"; then
    echo "Missing file argument unexpectedly accepted" >&2
    exit 1
fi
grep -Eq '^open-status=[1-9][0-9]*$' "$tmp/status"
wait_trace "$testfile"
gio open 'fpctest://host/item?a=%25&x=1'
wait_trace 'fpctest://host/item?a=%25&x=1'
rm "$exported/applications/$id-hidden.desktop"
d refresh
test ! -e "$tmp/share/applications/$id-hidden.desktop"
report=$(gio mime text/plain)
grep -Fq "$id.desktop" <<<"${report%%$'\n'*}"
echo default_gio_file_scheme_refresh=pass
mkdir -p "$tmp/permission-data/autostart"
printf '{"source":"user","enabled":true,"dbus":false,"commandline":["editor","--session"],"profile":"%s"}\n' "$tmp/profile" >"$tmp/permission-data/autostart/$id.json"
d session-autostart
wait_trace --session
echo session_autostart=pass
mkdir -p "$tmp/identities"
"$portal" --work "$tmp" --file-root "$tmp/linux-files" --app-identities "$tmp/identities" --document-root "$tmp/desktop-files" &
pid=$!
gdbus wait --session --timeout 8 org.freedesktop.portal.Desktop
: > "$TRACE"
"$probe" "$tmp" "$testfile"
wait_trace "$testfile"
if command -v xdotool >/dev/null; then
    : > "$TRACE"
    rm "$XDG_CONFIG_HOME/mimeapps.list"
    d choose "$testfile" &
    ui=$!
    win=$(timeout 8 xdotool search --sync --onlyvisible --name '^Open With$' | head -1)
    xdotool windowfocus "$win"
    sleep .45
    xdotool key alt+u Return
    for ((i=0;i<35;i++)); do if ! kill -0 "$ui" 2>/dev/null; then break; fi; sleep .1; done
    if kill -0 "$ui" 2>/dev/null; then kill "$ui";echo "No GTK selection" >&2;exit 1;fi
    wait "$ui"
    wait_trace "$testfile"
    grep -Fqx "text/plain=$id.desktop;" "$XDG_CONFIG_HOME/mimeapps.list"
    echo gtk_chooser_remember=pass
fi
