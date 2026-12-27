#!/usr/bin/env bash
# Check a local, freshly built tarball. Do not extract arbitrary downloads here.
set -euo pipefail
bundle=${1:-build/flatpak-compat-runtime.tar.gz}
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
expected=(bwrap-shim chroot-host guest-exec glycin-compat.so qt-tmpfile-compat.so
    flatpak-compat-{broker,desktop,gpu-probe,host,launch,media,portal,spawn})
diff -u <(printf '%s\n' "${expected[@]}" | LC_ALL=C sort) <(tar -tzf "$bundle" | LC_ALL=C sort)
tar -xzf "$bundle" -C "$root"
for item in "${expected[@]}"; do
    test -f "$root/$item" && test -x "$root/$item" && test ! -L "$root/$item" || exit 1
    readelf -h "$root/$item" >/dev/null
done
# Execute only on a native build. Cross checks use --inspect-only.
if [[ ${2-} != --inspect-only ]]; then
    "$root/flatpak-compat-launch" --help 2>&1 | grep -- '--app-backend='
fi
echo "Verified ${#expected[@]} runtime files"
