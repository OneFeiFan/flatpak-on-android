#!/usr/bin/env bash
set -euo pipefail
: "${NATIVE_DIR:?Set NATIVE_DIR to the directory with the USB check and portal}"
export NATIVE_DIR
if [[ ${1:-} != --isolated ]]; then
    export USB_PRIVATE_TEST=1
    exec dbus-run-session -- xvfb-run -a bash "$0" --isolated
fi
: "${USB_PRIVATE_TEST:?Use the private bus and display wrapper}"
work=$(mktemp -d)
children=()
cleanup() {
    for pid in "${children[@]}"; do kill "$pid" 2>/dev/null || :; done
    for pid in "${children[@]}"; do wait "$pid" 2>/dev/null || :; done
    rm -rf -- "$work"
}
trap cleanup EXIT
export HOME="$work/home" XDG_RUNTIME_DIR="$work/run" XDG_DATA_HOME="$work/data" XDG_CONFIG_HOME="$work/config"
export NO_AT_BRIDGE=1 GIO_USE_VFS=local GSETTINGS_BACKEND=memory
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR" "$XDG_DATA_HOME" "$XDG_CONFIG_HOME" "$work/ids"
echo marker >"$work/non-usb"
if "$NATIVE_DIR/flatpak-compat-host" usb-bridge "$work/invalid" org.example.FpcUSB 8 "$$" 8<"$work/non-usb" 2>/dev/null; then
    echo 'Host accepted an invalid USB FD' >&2; exit 1
fi
portal=("$NATIVE_DIR/flatpak-compat-portal" --work "$work" --app-identities "$work/ids")
name=org.freedesktop.portal.Desktop
"${portal[@]}" --usb-bridge "$work/missing" &
missing=$!
children+=("$missing")
gdbus wait --session --timeout 5 "$name"
xml=$(gdbus introspect --session --dest "$name" --object-path /org/freedesktop/portal/desktop)
[[ $xml == *org.freedesktop.portal.Settings* && $xml != *org.freedesktop.portal.Usb* ]]
echo usb_missing_backend_unregistered=pass
kill "$missing"
wait "$missing"
children=()
/usr/libexec/xdg-permission-store &
children+=("$!")
gdbus wait --session --timeout 6 org.freedesktop.impl.portal.PermissionStore
"$NATIVE_DIR/native-usb-check" mock "$work" &
bridge=$!
children+=("$bridge")
for ((i=0; i<80; ++i)); do [[ ! -S "$work/bridge" ]] || break; sleep .025; done
test -S "$work/bridge"
"${portal[@]}" --usb-bridge "$work/bridge" &
children+=("$!")
gdbus wait --session --timeout 6 "$name"
"$NATIVE_DIR/native-usb-check" verify "$work"
wait "$bridge"
