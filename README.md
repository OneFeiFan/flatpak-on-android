# Flatpak on Android

[简体中文](README.zh-CN.md) · [Project site](https://onefeifan.github.io/flatpak-on-android/) · [Android setup](guide/android.md) · [Compatibility](guide/compatibility.md) · [Contribute](CONTRIBUTING.md)

[![Native build](https://github.com/OneFeiFan/flatpak-on-android/actions/workflows/native.yml/badge.svg)](https://github.com/OneFeiFan/flatpak-on-android/actions/workflows/native.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-28745A)](LICENSE)

**Add Flatpak support to an existing Linux desktop on Android.** Start with a Linux environment set up through PRoot or chroot, a working X11 display such as Termux:X11, and Flatpak installed inside Linux.

When Bubblewrap cannot create the namespaces it needs, this experimental C/C++ compatibility layer helps `flatpak run` launch trusted apps and connect them to Linux desktop portals.

让 Android 上已有的 Linux 环境支持 Flatpak。[中文入门](README.zh-CN.md)

**Security boundary** — Apps can share the host UID, processes, files and network. Treat them as local programs. Flatseal settings and portal prompts do not restore upstream sandbox isolation. Read [SECURITY.md](SECURITY.md) before deploying.

## What works

- **Desktop integration** — Launch from Openbox, choose a default app, open a file with another handler and manage per-app overrides with Flatseal.
- **Desktop portals** — File selection, notifications, background requests, screen sharing and remote clipboard work with the corresponding Linux services. Document sharing uses copies where FUSE is unavailable.
- **Graphics** — Probe KGSL or an explicitly configured VirGL endpoint inside the app runtime. If neither works, use software rendering.
- **Optional services** — USB, location, realtime scheduling and GameMode depend on host services and permissions. [See what was tested](guide/compatibility.md).

Install your apps and their matching Flatpak runtimes separately. The project ships no Linux image, app store, apps or GPU drivers. The native launcher requires no Python or shell scripts.

## Start on ARM64

[v0.1.2](https://github.com/OneFeiFan/flatpak-on-android/releases/tag/v0.1.2) adds a native installer and a `doctor` command. It also fixes prepared chroot restarts and keeps file handlers alive when `gio open` returns. [See the phone results](guide/compatibility.md#v012-checks), including KGSL acceleration on one Adreno device.

1. Download `android-code.tar.gz` and `SHA256SUMS` from the release. Check the archive with `sha256sum -c SHA256SUMS --ignore-missing` in the download directory. Look for `android-code.tar.gz: OK`.
2. Follow the [Termux setup guide](guide/android.md) to install the 13 ARM64 files in a new private directory. Keep your existing Linux guest and Flatpak installation.
3. Start with PRoot for both the desktop and the app. If your host already provides a chroot, see the [four tested combinations](guide/compatibility.md#backend-matrix) before choosing the app backend.

On one ARM64 phone we opened Calculator, Flatseal, Kate, VS Code and Chromium. Calculator opened in all four combinations. The broader desktop and portal tests used PRoot for both layers.

## Build on Linux

On Ubuntu 22.04 with the [development packages](guide/build.md) installed, build and inspect a native bundle.

```sh
git clone https://github.com/OneFeiFan/flatpak-on-android.git
cd flatpak-on-android
make -j2 runtime-bundle
build/native/flatpak-compat-launch --help
bash tests/check-package.sh
```

This creates `build/flatpak-compat-runtime.tar.gz` with **13 ELF files for the build machine**. An x86-64 build runs on x86-64 Linux. For a phone, follow the [ARM64 build instructions](guide/build.md#arm64-for-android) and [Termux deployment guide](guide/android.md).

## How an app starts

```text
Openbox menu → flatpak run --user → bwrap-shim → broker → PRoot or chroot → app
                                                                           │
Linux desktop services ← compatibility portals ← filtered D-Bus connection ──┘
```

The launcher starts a private desktop session. Flatpak still resolves the app, runtime and overrides. The broker translates supported launch requests. [Architecture and limits](guide/compatibility.md) describes where behavior differs.

## Help test a device

[Report a compatibility issue](https://github.com/OneFeiFan/flatpak-on-android/issues/new?template=compatibility.md) or [send a patch](CONTRIBUTING.md). Reports from other Android hosts, GPUs and Linux distributions are especially useful. Include the first error and remove personal data.

## Credits and license

Built around [Flatpak](https://flatpak.org/), [PRoot](https://proot-me.github.io/), [Termux:X11](https://github.com/termux/termux-x11) and the [XDG Desktop Portal APIs](https://flatpak.github.io/xdg-desktop-portal/). Independent community project. Original sources are available under the [MIT license](LICENSE). [Third-party components](THIRD_PARTY.md) retain their own licenses.
