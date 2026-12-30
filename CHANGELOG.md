# Changelog

## 0.1.2 — Desktop restarts, file opening and installation

- Support local X11 screen suffixes, clean both D-Bus configurations and recover recognized, inactive prepared chroot sessions. Busy or unknown work directories are left intact.
- Hand off direct PRoot file open requests so callers receive the opener status and the new application can finish starting.
- Add native `install` and `doctor` commands. Same-ABI builds now include `flatpak-compat-media` in the build directory.
- Expand CI to cover desktop and portal fixtures, restart and upgrade checks. Fix the USB dialog test sending key release to a closed window.
- [Verify the KGSL path](guide/compatibility.md#v012-checks) in Chromium and VS Code on one Android phone. Drivers remain separate from the runtime.

## 0.1.1 — Secret portal fix for PRoot

- Fixed the first Secret request failing with `Cannot access file descriptor` when the outer PRoot guest lacked `/dev/urandom`. Existing app secrets stay in the desktop state directory.
- Published the [ARM64 runtime and matching source](https://github.com/OneFeiFan/flatpak-on-android/releases/tag/v0.1.1) for prepared Linux desktops on Android. Stop the desktop and extract the new bundle into a fresh directory. Reuse the existing state path.
- Documented [all four PRoot and chroot launch combinations](guide/compatibility.md#backend-matrix), including mount service placement and DNS configuration for prepared chroots.

## 0.1.0 — First public source preview

- Native C/C++ desktop launcher, Bubblewrap-compatible shim, broker, PRoot path and optional chroot backend.
- Linux application catalog, default handlers, Flatseal overrides, document handoff, desktop portals and optional audio and screen sharing.
- KGSL and VirGL selection with software fallback. Optional USB, location, realtime and GameMode integrations.
- English and Chinese guides, explicit source manifest and isolated development checks.

This preview is intended for trusted applications and prepared Linux environments. See the [test matrix](guide/compatibility.md) before deployment.
