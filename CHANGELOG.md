# Changelog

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
