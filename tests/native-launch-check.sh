#!/usr/bin/env bash
set -euo pipefail
: "${NATIVE_DIR:?Use make check-native-launch}"
umask 077
root=$(mktemp -d /tmp/fpc-launch.XXXXXX)
trap 'rm -rf -- "$root"' EXIT
"$NATIVE_DIR/native-launch-check" "$root"
cmp "$NATIVE_DIR/flatpak-compat-host" "$NATIVE_DIR/flatpak-compat-media"
launch="$NATIVE_DIR/flatpak-compat-launch"
prefix="$root/install"
"$launch" install --prefix="$prefix"
first=$(readlink "$prefix/current")
echo keep > "$prefix/user-data"
"$launch" install --prefix="$prefix"
second=$(readlink "$prefix/current")
test "$first" != "$second"
test -x "$prefix/$first/flatpak-compat-launch"
test "$(cat "$prefix/user-data")" = keep
# A missing member may not switch the active tree.
mkdir "$root/broken"
cp "$launch" "$root/broken/"
if "$root/broken/flatpak-compat-launch" install --prefix="$prefix" 2>"$root/error"; then exit 1; fi
grep -q bwrap-shim "$root/error"
test "$(readlink "$prefix/current")" = "$second"
# Negative preflight does not create user data or start a display.
if "$prefix/current/flatpak-compat-launch" doctor --state="$root/empty" >"$root/log"; then exit 1; fi
grep -q 'error .*usr/bin/flatpak' "$root/log"
grep -q 'error .*usr/bin/openbox' "$root/log"
grep -q 'ok runtime .*flatpak-compat-media' "$root/log"
test ! -e "$root/empty"
echo install_upgrade_diagnostics=pass
