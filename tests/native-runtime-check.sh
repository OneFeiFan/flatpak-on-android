#!/usr/bin/env bash
set -euo pipefail
: "${NATIVE_DIR:?Set NATIVE_DIR to the directory containing the native test programs}"
export NATIVE_DIR
"$NATIVE_DIR/native-runtime-bwrap" "$NATIVE_DIR/guest-exec"
runtime="$(mktemp -d)"
trap 'rm -rf -- "$runtime"' EXIT
export XDG_RUNTIME_DIR="$runtime" HOME="$runtime/home" NO_AT_BRIDGE=1 GSETTINGS_BACKEND=memory GIO_USE_VFS=local
mkdir -p "$HOME" "$runtime/work"/{document-copies,desktop-files,linux-files,ids,permission-data}
dbus-run-session -- xvfb-run -a bash -euc '
    work="$XDG_RUNTIME_DIR/work"
    "$NATIVE_DIR/flatpak-compat-portal" --work "$work" --app-identities "$work/ids" \
        --file-root "$work/linux-files" --document-root "$work/desktop-files" &
    portal=$!
    trap "kill $portal 2>/dev/null || true; wait $portal || true" EXIT
    gdbus wait --session --timeout 8 org.freedesktop.portal.Desktop
    "$NATIVE_DIR/native-runtime-check" "$work"
'
