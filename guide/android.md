# Run Flatpak apps in Termux with PRoot

[中文手册](NATIVE-DESKTOP.md) · [Build](build.md) · [Evidence and limits](compatibility.md)

This guide assumes an ARM64 Android host with a Linux guest and at least one trusted Flatpak app installed for the user. The launcher runs as the **ordinary app UID**. It refuses UID 0. A root shell is unnecessary for the PRoot path. Kernel policy and the host's ability to run PRoot still matter.

## 1. Check your host and guest

- The host provides PRoot, dbus-daemon and a working Termux:X11 installation with `$PREFIX/libexec/termux-x11/loader.apk`. A plain Linux shell on a PC does not provide the Android loader. Open the Termux:X11 display activity for the session.
- Use a short, absolute state path in the host's private storage. Avoid spaces, colons and exclamation marks. Keep the installation out of shared Android storage.
- The guest needs Flatpak, xdg-dbus-proxy, Openbox, Dunst, the XDG permission store, GTK 3, GLib tools, X11, libxml2 and libarchive. The launcher looks for the Debian layout including `/usr/libexec/xdg-permission-store`.
- Place the Linux filesystem under `$state/session` or provide `--session=/absolute/path/to/rootfs`. The main Flatpak user installation is `$state/installed/flatpak`, with its own `app`, `runtime`, `repo` and exports. Point the launcher at the prepared state tree. A system-wide Flatpak installation or another user's default directory will not appear automatically.

The [guest preparation helper](build.md#guest-preparation) is optional. A fresh guest has no installed applications. Obtain applications and runtimes separately through your preferred Flatpak tooling.

## 2. Install the runtime and start the desktop

Download `android-code.tar.gz` and `SHA256SUMS` from [v0.1.1](https://github.com/OneFeiFan/flatpak-on-android/releases/tag/v0.1.1) or [build the ARM64 archive](build.md#arm64-for-android). For a release download, run `sha256sum -c SHA256SUMS --ignore-missing` in the download directory and check that `android-code.tar.gz` reports `OK`. Put the archive in the phone's Download directory.

Replace the state path in both terminals with the directory you prepared. Exit the old desktop first. When upgrading, unpack the complete bundle in a fresh directory and keep the same state path so your apps, overrides and existing secrets remain available.

```sh
umask 077
state="$HOME/fpc"
bin="$HOME/.local/lib/fpc-native-0.1.1"
mkdir -p "$bin"
tar -xzf /sdcard/Download/android-code.tar.gz -C "$bin"
"$bin/flatpak-compat-launch" desktop --installed --state="$state" --software-rendering
```

Keep this terminal running. Expect `desktop_installed_ready=1` and a nonzero UID. In Openbox, right-click the desktop and open **Flatpak Applications**. Choose a trusted app. When this works, remove `--software-rendering` for [automatic graphics selection](GPU-BACKENDS.md). The runtime may temporarily remove owner write permission on the host's own X11 loader library and normally restores it after startup. An uncatchable exit can interrupt restoration.

## 3. Inspect and stop the session

In a second Termux terminal, use the same state path. Use the same `--session` or `--profiles-from` paths too if you supplied them. Arguments after `--exec` belong to the guest command.

```sh
state="$HOME/fpc"
launch="$HOME/.local/lib/fpc-native-0.1.1/flatpak-compat-launch"
"$launch" --state="$state" --profile=installed --exec /usr/bin/flatpak list --user --app
"$launch" --state="$state" --exec /usr/bin/gio mime text/plain
```

To stop this desktop cleanly, use Openbox's exit action or run the following in the second terminal.

```sh
"$launch" --state="$state" --exec /usr/bin/openbox --exit
```

## Options and common problems

| Symptom or goal | What to check |
| --- | --- |
| Chroot mount or DNS errors | Check [where the mount service runs and how DNS is provided](compatibility.md#chroot-setup-checks). |
| Empty menu | Check the user app list above, its installed runtimes and the active exports. Refresh the menu. Inspect `$state/desktop-logs/catalog.log`. |
| Session fails before readiness | Check the earliest service error under `$state/desktop-logs`. Verify the X11 loader, display, Linux executables and state path length. |
| Manage overrides | Install Flatseal separately and add `--flatseal=installed`. For a separate PRoot profile source, use `--private-overrides` with its own state directory. |
| Audio or screen sharing | Add `--audio` after configuring host PulseAudio. Enable `--linux-screencast` only with the PipeWire overlay. Add `--linux-remote-desktop` for remote input and clipboard. |
| Secret fails with `Cannot access file descriptor` | In an outer PRoot session, upgrade to v0.1.1 and restart the desktop. The launcher maps `/dev/urandom` so the portal can generate a first secret. |
| Prepared chroot | Use `--prepared-chroot` inside it, a local X display such as `:0` and an empty, app-owned `/work` with mode 0700. The inner backend defaults to PRoot. Explicit inner chroot needs an authorized service and `--chroot-socket=PATH`. |

A secondary display is optional. The launcher does not create a phone virtual display for you. Never post raw device logs or media pairing files in public issues.
