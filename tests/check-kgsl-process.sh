#!/bin/sh
# Run as the owner of the desktop on the outer host while the app is open.
set -eu
[ "$#" = 4 ] || { echo "usage: $0 APP_ID APP_LOG GPU_PID WORK" >&2; exit 2; }
app=$1 log=$2 pid=$3 work=$4
fail() { echo "$*" >&2; exit 1; }
case "$pid" in ''|*[!0-9]*) fail "Expected numeric GPU PID";; esac
case "$work" in /*) ;; *) fail "Use the absolute work path from desktop_installed_ready";; esac
proc=/proc/$pid
uid=$(id -u)
[ "$uid" != 0 ] && [ "$(stat -c %u "$proc")" = "$uid" ] || fail "Expected your ordinary desktop UID"
[ -r "$proc/maps" ] && [ -r "$proc/cmdline" ] || fail "Process information unavailable to this UID"
grep -F "FlatpakGraphics app=$app backend=kgsl hardware_renderer=" "$log" | tail -n 1 |
    grep -E 'hardware_renderer=(FD[0-9]+|.*Adreno)' || fail "Missing successful KGSL runtime probe"
# Chromium can rewrite argv as one space-separated process title.
tr '\000' ' ' < "$proc/cmdline" | grep -Eq '(^| )--type=gpu-process( |$)' || fail "Expected a Chromium or Electron GPU process"
grep -Fq " $work/gpu/lib/libEGL_mesa.so" "$proc/maps" || fail "Session EGL implementation not loaded"
grep -Fq " $work/gpu/lib/libgallium" "$proc/maps" || fail "Session Gallium implementation not loaded"
for fd in "$proc"/fd/*; do
    if [ "$(readlink "$fd" 2>/dev/null || :)" = /dev/kgsl-3d0 ]; then
        printf 'uid=%s gpu_pid=%s session_mesa=loaded kgsl_device=open\n' "$uid" "$pid"
        exit 0
    fi
done
fail "Cannot confirm an open KGSL descriptor"
