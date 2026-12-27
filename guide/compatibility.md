# Compatibility and test evidence

[Deployment](android.md) · [中文部署](NATIVE-DESKTOP.md) · [Report a problem](https://github.com/OneFeiFan/flatpak-on-android/issues/new?template=compatibility.md)

The project targets trusted Linux applications on Android hosts where the normal Bubblewrap setup cannot run. It does not implement every Bubblewrap option or desktop portal method. Support depends on the host, the Flatpak runtime, app permissions and sometimes a separate Linux service.

## What happens at launch

1. The [launcher](../src/native-launch.cc) creates session directories and D-Bus services. The [desktop catalog](../src/native-desktop.cc) reads installed Flatpak exports and applies [override policy](../src/native-policy.hh).
2. The real Flatpak executable resolves the user's app and runtime. `FLATPAK_BWRAP` selects the [shim](../src/bwrap-shim.cc) for this session. It forwards arguments and file descriptors to the [broker](../src/native-broker.cc).
3. The [filesystem planner](../src/native-rootfs.cc) translates supported mappings. The broker starts the application through PRoot by default. An optional [chroot helper](../src/chroot-host.c) requires separate host authorization. An outer chroot does not imply an inner one.
4. Application requests reach the [portal service](../src/native-portal.cc) over the desktop bus. Optional host endpoints are passed to the service. They are not general application grants.

PRoot shares important host resources. Read-only mapping requests, network flags and other sandbox policies can have weaker or missing enforcement. The application should be as trustworthy as a regular local program. Use [private state and least privilege](../SECURITY.md).

## What has been observed

The following summarizes development builds across several stages, not a complete retest of every combination. The phone tests used one ARM64 Android host, a separate virtual display, Termux:X11 and ordinary application credentials with no effective capabilities. The test harness switched UID from a privileged shell, so its SELinux domain can differ from a normal app start. Cross-device compatibility remains open.

| Area | Evidence | Remaining limit |
| --- | --- | --- |
| Desktop | On the phone, Openbox launched a Kate window and Flatseal showed GNOME Calculator and its icon. | Individual applications may still require a rule or a compatible runtime. |
| Flatseal | On the phone, disabling network removed `network` from a fresh Calculator instance's `/.flatpak-info`. Re-enabling restored it. The test used private overrides. | This proved policy propagation, not network isolation. |
| File access | Linux tests covered persistent copies, revocation, source replacement checks and cross-client rejection. | File snapshots cannot provide full FUSE semantics. |
| Screen sharing | A client in the VS Code Flatpak environment received three 1280×800 PipeWire frames with the expected test colors on the phone. | Requires a working X11 capture helper and private PipeWire installation. |
| InputCapture | A real libei client in the Calculator Flatpak received a synthetic pointer frame from a libeis test backend. Session ownership, release and backend loss were checked. | No physical input was captured. Openbox alone does not implement the production backend. |
| [Graphics](GPU-BACKENDS.md) | VirGL completed two EGL pixel readbacks in the GIMP runtime on WSL. A stale socket triggered software fallback. | No GIMP UI test in this check. VirGL on an Android GPU and Vulkan forwarding remain unverified. |
| [USB](USB-HOST.md) | A private Linux bus and mock bridge exercised filtering, consent, FD transfer, duplicate requests and disconnect. | One pre-authorized device and app. Real Android USB authorization and I/O remain unverified. |
| [Realtime, Location and GameMode](HOST-PORTALS.md) | Tests used private services for thread checks, precision filters and cleanup. Stalling the bus left Settings available. | No real scheduling changes, performance measurements or location data. |
| Missing services | On the phone the integrated launcher selected software rendering, kept basic portals and opened Flatseal with missing host endpoints. | Optional interfaces require the corresponding service. Explicit screen capture still needs its overlay. |

## 中文摘要

手机验证使用一台 ARM64 设备和独立副屏，应用使用普通 UID。测试环境经特权 Shell 切换 UID，SELinux 域可能与宿主直接启动时不同。Flatseal 的权限配置可在下一次启动生效，PRoot 无法保证网络隔离。录屏验证了实际画面，InputCapture 使用真实协议传输合成指针事件。VirGL 在 WSL 的真实 Flatpak 运行时内验证，USB、定位、调度和 GameMode 主要使用模拟服务。欢迎补充不同宿主、GPU 和发行版的验证结果。
