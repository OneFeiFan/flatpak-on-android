#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
if [ "${1:-}" != --private ];then
    unset WAYLAND_DISPLAY WAYLAND_SOCKET
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 960x720x24' bash tests/native-media.sh --private "$@"
fi
shift
export NO_AT_BRIDGE=1 GDK_BACKEND=x11 GIO_USE_VFS=local GTK_USE_PORTAL=0 GSETTINGS_BACKEND=memory
bin="${NATIVE_DIR:-$PWD/build/native}"
tmp=$(mktemp -d)
cleanup(){
    if [ -n "${wm:-}" ];then kill "$wm" 2>/dev/null||:;wait "$wm"||:;fi
    if [ -n "${pid:-}" ];then kill "$pid" 2>/dev/null||:;wait "$pid"||:;fi
    if [ -n "${peer:-}" ];then kill "$peer" 2>/dev/null||:;wait "$peer"||:;fi
    if [ -n "${control:-}" ];then kill "$control" 2>/dev/null||:;wait "$control"||:;fi
    if [ -e "$tmp/peer-error" ];then cat "$tmp/peer-error";fi
    rm -rf -- "$tmp"
}
trap cleanup EXIT
export HOME="$tmp/home" XDG_RUNTIME_DIR="$tmp/run" XDG_CONFIG_HOME="$tmp/config" XDG_DATA_HOME="$tmp/share" XDG_CACHE_HOME="$tmp/cache"
mkdir -m 700 "$HOME" "$tmp"/{run,config,share,cache,bin,broker,identities,linux-files}
ln -s "$bin/flatpak-compat-host" "$tmp/broker/flatpak-compat-media"
for f in pipewire pw-link pw-dump;do ln -s "$(command -v "$f")" "$tmp/bin/$f";done
if [ -n "${PIPEWIRE_PREFIX:-}" ]; then ln -s "$PIPEWIRE_PREFIX/lib" "$tmp/lib"; fi
if [[ "$*" == *cast-window* ]]; then
    if command -v openbox >/dev/null; then openbox &
    else xfwm4 --compositor=off & fi
    wm=$!
    for i in {1..40}; do
        if xprop -root _NET_SUPPORTING_WM_CHECK |grep -q 'window id';then break;fi
        sleep .1
    done
fi
if [[ "$*" == *cast* ]]; then
    cc ${MEDIA_CFLAGS:-$(pkg-config --cflags libpipewire-0.3 gio-unix-2.0)} -O2 -o "$tmp/bin/fpc-x11-stream" src/linux-x11-stream.c ${MEDIA_LIBS:-$(pkg-config --libs libpipewire-0.3 x11 xcomposite xfixes gio-unix-2.0)}
    cc ${MEDIA_CFLAGS:-$(pkg-config --cflags libpipewire-0.3 gio-unix-2.0)} -DFPC_TEST_LINUX -O2 -o "$tmp/cast" tests/screencast-portal-probe.c ${MEDIA_LIBS:-$(pkg-config --libs libpipewire-0.3 x11 gio-unix-2.0)}
fi
cc ${MEDIA_CFLAGS:-$(pkg-config --cflags gio-unix-2.0)} -DFPC_TEST_LINUX "-DSTATE=\"$tmp/\"" -O2 -o "$tmp/clip" tests/remote-clipboard-probe.c ${MEDIA_LIBS:-$(pkg-config --libs gio-unix-2.0)}
"$bin/flatpak-compat-portal" --work "$tmp" --remote-clipboard --screencast --pipewire-root "$tmp" --file-root "$tmp/linux-files" &
pid=$!
gdbus wait --session --timeout 8 org.freedesktop.portal.Desktop
for mode in "$@"; do
    rm -f "$tmp"/{denied,local-intact,remote-ready,local-ready,pasted,closed,local-restored}
    case "$mode" in
        cast*) exe=cast;arg=;title='Share Linux X11 display'
            if [ "$mode" = cast-window ];then arg=--window;title='Choose a Linux screen source';fi ;;
        *) exe=clip;arg="$mode";title='Share Linux desktop'
            /usr/bin/python3 -B tests/remote-clipboard-peer.py "$tmp" "$arg" &
            peer=$! ;;
    esac
    (
        win=$(timeout 7 xdotool search --sync --onlyvisible --name "^$title$" |head -1)
        xdotool windowfocus "$win"
        sleep .25
        case "$mode" in
          --deny) xdotool key Escape ;;
          cast-window)
              xdotool key Down; sleep .15; xdotool key alt+s ;;
          *) xdotool key alt+s ;;
        esac
    ) &
    control=$!
    timeout 22 "$tmp/$exe" "$arg"
    wait "$control";control=
    if [ -n "${peer:-}" ];then wait "$peer";peer=;fi
done
