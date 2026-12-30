# Build a Flatpak compatibility runtime

[Overview](../README.md) · [Deploy to Android](android.md) · [中文部署](NATIVE-DESKTOP.md)

Pick a target before you compile. Use a native Linux build to work on the launcher or test the package layout. On an ARM64 Android phone, the outer host needs executables it can load outside the Debian guest.

## Linux development build

The reference build uses Ubuntu 22.04, GCC 11, C++17, GNU Make and a glibc development installation with static libraries. Run the build as a regular user.

```sh
sudo apt-get update
sudo apt-get install -y build-essential pkg-config libjson-c-dev libxml2-dev libarchive-dev \
    libgtk-3-dev libglib2.0-dev libx11-dev libxss-dev libxtst-dev zlib1g-dev
make -j2 check-package
```

Expect `Verified 13 runtime files`. The check validates the archive contents and ELF headers, then runs the extracted launcher with `--help`. It never starts an X11 desktop. The output is `build/flatpak-compat-runtime.tar.gz`. No Flatpak apps, system image or drivers are bundled.

## ARM64 for Android

Use an ARM64 GNU/Linux builder with the dependencies above, or a cross toolchain with **target** headers and libraries. For a cross build set `CC=aarch64-linux-gnu-gcc`, `CXX=aarch64-linux-gnu-g++`, `PKG_CONFIG_SYSROOT_DIR` and `PKG_CONFIG_LIBDIR` for the ARM64 sysroot. Include the sysroot and library search paths through your compiler settings. Check that pkg-config resolves ARM64, including GTK, GLib, libxml2 and X11. The build targets do not select a CPU from their output names.

The guest uses dynamically linked Linux libraries. The launcher, broker, host helper and chroot helper on the outside use static linking. Keep their output directories separate. From an ARM64 build environment run these commands.

```sh
make -j2 native-guest NATIVE_DIR=build/linux-arm64
make native-static-host HOST_DIR=build/host-arm64
make pack-runtime NATIVE_DIR=build/linux-arm64 HOST_DIR=build/host-arm64 \
    BUNDLE=build/android/android-code.tar.gz
bash tests/check-package.sh build/android/android-code.tar.gz --inspect-only
readelf -h build/host-arm64/flatpak-compat-launch
```

Check for `AArch64` in the ELF header. None of the four outer programs should list an interpreter in `readelf -l`. If the toolchain cannot link a static library, install the matching ARM64 development archive. Set `ARCHIVE_LIBS` to the static link flags for your libarchive build if it needs extra compression libraries. The reference toolchain used Ubuntu Jammy ARM64 archives, static json-c, libarchive and zlib. The media helper inside the guest uses the guest build of the host utility.

## Guest preparation

An existing Linux tree with the [required desktop components](android.md) is the simplest starting point. The optional [Debian helper](../tools/build-android-bundle.py) assembles a Debian Bookworm ARM64 test environment from the Debian OCI image and packages. This development utility needs network access, Python 3, tar, apt, dpkg, Clang, LLD and access to the Ubuntu GCC 11 ARM64 cross packages. It does not install an application.

```sh
python3 -B tools/build-android-bundle.py build/android
python3 -B tools/build-android-bundle.py --file-portal-overlay build/android
python3 -B tools/build-android-bundle.py --desktop-overlay build/android
```

The base archive contains a `session/` tree and development fixtures. To assemble a **fresh** state directory with GNU tar, extract only the guest and then layer the two dependency archives into it. Do this on a Linux filesystem that preserves symlinks. Do not overlay an existing personal installation.

```sh
mkdir -m 700 build/new-state
tar -xzf build/android/android-session.tar.gz -C build/new-state session
tar -xzf build/android/android-file-portal.tar.gz -C build/new-state/session
tar -xzf build/android/android-desktop.tar.gz -C build/new-state/session
```

Transfer the resulting tree with symlinks intact. Keep executable files in the host's private storage. The helper downloads current repository metadata and extracts packages without running all maintainer scripts. If desktop caches or schemas are absent, prepare them inside the guest or use an existing configured Linux desktop. The build is not pinned to an immutable set of Debian packages.

## Optional components

- `--portal-tools-overlay` adds PCManFM and the GTK portal backend. `--screencast-overlay` also needs Meson, Ninja and pkg-config and builds a private PipeWire tree. Check for `/opt/fpc-pipewire/bin/fpc-x11-stream` before enabling screen sharing.
- [GPU packaging](../tools/build-android-gpu.py) expects a specific, checksum-verified Mesa archive, the compiled [ARM64 probe](../tests/android-gpu-probe.c) and matching dependencies. [VirGL setup](GPU-BACKENDS.md) uses a host vtest service.
- The [Android media companion](../media-android/AndroidManifest.xml) is optional. Run `python3 -B tools/build-android-media.py --help` for SDK, signing and output arguments. Keep signing keys and credentials outside the repository. The basic desktop works without this APK.

## Targeted checks

`make native-runtime` builds all 13 runtime files in `build/native/`, including the guest media helper. A same-ABI desktop can use this directory directly. Mixed-ABI builds still need `pack-runtime` to select the correct host and guest files.

For the checks in CI, add the following packages to the build dependencies above. Run as a regular user. The desktop checks use temporary profiles, private D-Bus sessions and Xvfb displays. Run the GUI targets sequentially.

```sh
sudo apt-get install -y flatpak dbus-x11 libglib2.0-bin xvfb xauth xdotool x11-utils dunst \
    shared-mime-info xdg-desktop-portal xdg-desktop-portal-gtk desktop-file-utils fonts-dejavu-core
make -j2 check-package
make -j2 check-native-gpu check-native-policy check-native-launch
make check-native-desktop check-native-session check-native-tools
make check-native-runtime check-native-extra check-native-usb check-native-host-portals
```

| Target | Scope | Extra requirements |
| --- | --- | --- |
| `make check-package` | Same-architecture runtime and file layout | binutils, GNU tar |
| `make check-native-launch` | Repeated D-Bus startup, abandoned work, install switch, missing dependencies | dbus-daemon, writable private temp directory |
| `make check-native-desktop` | Menu, icons, default handler, opener and chooser | Xvfb, xauth, GIO, shared MIME data, xdotool for chooser |
| `make check-native-session` | Notifications and autostart | Private display and bus, Dunst, xdg-permission-store |
| `make check-native-tools` | Print, screenshot, color picker and shortcuts | Private display and bus, xdotool, xdg-desktop-portal-gtk |
| `make check-native-runtime` | Flatpak service, launcher and portal fixtures | Private display and bus, gdbus |
| `make check-native-policy` | User Flatpak overrides | Flatpak at `/usr/bin/flatpak` |
| `make check-native-gpu` | Socket identity, mount plans and graphics overrides | No live GPU service |
| `make check-native-host-portals` | Controlled host services, missing endpoints and stalled bus | Xvfb, xauth, xdotool, D-Bus and gdbus |
| `make check-native-usb` | Mock FD transfer, approval, refusal and disconnect | Same tools plus xdg-permission-store |
| `make check-native-extra` | Selected desktop portal requests | Private display and bus, xdotool |

On Ubuntu the permission store is installed by `xdg-desktop-portal` under `/usr/libexec/`. The actual desktop additionally needs Openbox and xdg-dbus-proxy. Optional live graphics, PipeWire and hardware checks need their own backends and run separately.

Run desktop tests from a disposable environment. For a source export use `make native-source`. It reads [the explicit manifest](../packaging/source-files.txt) and writes `build/flatpak-compat-native-source.tar.gz`.
