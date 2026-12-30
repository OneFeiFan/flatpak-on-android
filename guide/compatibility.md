# Compatibility and test evidence

[Deployment](android.md) · [中文部署](NATIVE-DESKTOP.md) · [Report a problem](https://github.com/OneFeiFan/flatpak-on-android/issues/new?template=compatibility.md)

The project targets trusted Linux applications on Android hosts where the normal Bubblewrap setup cannot run. It does not implement every Bubblewrap option or desktop portal method. Support depends on the host, the Flatpak runtime, app permissions and sometimes a separate Linux service.

## What happens at launch

1. The [launcher](../src/native-launch.cc) creates session directories and D-Bus services. The [desktop catalog](../src/native-desktop.cc) reads installed Flatpak exports and applies [override policy](../src/native-policy.hh).
2. The real Flatpak executable resolves the user's app and runtime. `FLATPAK_BWRAP` selects the [shim](../src/bwrap-shim.cc) for this session. It forwards arguments and file descriptors to the [broker](../src/native-broker.cc).
3. The [filesystem planner](../src/native-rootfs.cc) translates supported mappings. The broker starts the application through PRoot by default. An optional [chroot helper](../src/chroot-host.c) requires separate host authorization. An outer chroot does not imply an inner one.
4. Application requests reach the [portal service](../src/native-portal.cc) over the desktop bus. Optional host endpoints are passed to the service. They are not general application grants.

PRoot shares important host resources. Read-only mapping requests, network flags and other sandbox policies can have weaker or missing enforcement. The application should be as trustworthy as a regular local program. Use [private state and least privilege](../SECURITY.md).

## Backend matrix

The **outer layer** runs the Linux desktop. The **inner layer** runs each Flatpak application. Choose the app backend with `--app-backend=proot` or `--app-backend=chroot`. PRoot is the default. Use `--prepared-chroot` only when starting the launcher inside a chroot that the host has already set up.

We opened GNOME Calculator on an ARM64 Xiaomi 23127PN0CC running Android 17 with Debian 12 and Termux:X11 on a secondary display. Each run used an explicit backend. We checked the window, keyboard interaction, broker log and the mount namespace of the running process.

| Desktop | App | Calculator | Mounts seen by the app |
| --- | --- | --- | --- |
| PRoot | PRoot | Opened | Shares the Android host mount namespace |
| PRoot | Chroot | Opened | Private mount namespace for the app |
| Chroot | PRoot | Opened | Shares the prepared desktop's private mount namespace |
| Chroot | Chroot | Opened | Separate private mount namespaces for the desktop and app |

Every app ran under the ordinary Termux UID with no effective capabilities and `NoNewPrivs=1`. The test harness switched UID from a privileged shell, so the SELinux domain can differ from a direct Termux launch. The prepared outer chroot used a private mount namespace. Hosts that cannot create one will have different isolation properties.

Both inner chroot runs showed read-only `/app`, `/usr` and `/proc` mounts. The test mounts did not propagate back to Android. A read-only `/proc` can still show host processes. These results do not establish a full Flatpak sandbox.

### Chroot setup checks

- **Mount service** — Start the authorized `chroot-host` in the same mount namespace as the outer desktop, and run the desktop itself as the ordinary app UID. Pass the helper socket with `--chroot-socket=PATH`. A service outside the outer namespace could not reopen sources under the private `/work` tree. Keep the source identity checks enabled.
- **DNS** — A loopback-only `/etc/resolv.conf` failed in the prepared guest because it had no local resolver. Providing a working resolver configuration as a read-only bind inside that namespace restored lookups with both app backends.
- **Copied installations** — PRoot's absolute `.l2s` links may still point at the original object store. For the test copy, we rebuilt those links as hard links to objects inside the copy. Check the runtime's `metadata` target before treating a missing runtime error as a backend failure.

## v0.1.2 checks

These targeted checks cover v0.1.2. They used an ARM64 Xiaomi 23127PN0CC running Android 17, a separate virtual display, and the ordinary Termux UID for the desktop, Flatpak and applications. The guest reported Flatpak 1.14.10. The four-combination table above records earlier tests.

| Check | Observed result |
| --- | --- |
| Install and upgrade | The new launcher installed a complete runtime, changed `current` on upgrade and kept the previous version. Preflight reported zero required failures. The Linux text handler remained Kate. |
| Prepared chroot | Two launches with `DISPLAY=:0.0` reached desktop readiness. Both exits left an empty `/work` and kept the configuration. A separate forced launcher exit followed by a restart also preserved the configuration. Privileged setup was confined to a temporary private mount namespace. |
| Direct open | In PRoot, `--exec /usr/bin/gio open /work/linux-files/qa012.txt` returned 0 before the Kate window check. A missing argument returned 1. Keep the desktop running. |
| Hardware graphics | With the optional Mesa bundle, Chromium and VS Code displayed windows. Both application runtimes passed the EGL pixel check with `FD750`. Each GPU process loaded the session Mesa libraries and held an open KGSL descriptor. [Reproduce the check](GPU-BACKENDS.md#真机确认-kgsl). |
| Software fallback | A deliberately invalid driver archive produced a diagnostic in `gpu.log`. The desktop reported `graphics=software` and opened a document in Kate. |

The short-lived opener fix and software fallback were tested after the accelerated run. These checks do not establish hardware video decoding, Vulkan support, performance or compatibility with another GPU.

## Desktop and portal regression

The full desktop run used PRoot for both layers. The four launch checks used the pre-fix launcher. For v0.1.1 we retested the affected Secret portal with both inner backends under outer PRoot, then checked the packaged launcher with a real Flatpak client. The chroot desktop path does not use the new PRoot binding.

| Area | Observed on the phone | Scope |
| --- | --- | --- |
| Applications | Calculator, Flatseal, Kate, VS Code and Chromium displayed windows. Kate opened the selected text file. | The tests covered startup and selected interactions. Chromium logged EGL errors and used software rendering. |
| Desktop handlers | The chooser listed Kate and VS Code. The default survived a catalog refresh. URI forwarding preserved the query and fragment. | A short-lived opener failed in this earlier run. See the [v0.1.2 check](#v012-checks) for the fix. |
| Flatseal | The Calculator icon appeared. Disabling network removed `network` from a fresh instance's `/.flatpak-info`. Re-enabling restored it. | Private overrides were used. PRoot cannot guarantee network isolation. |
| Secret | Two requests from the same Flatpak returned the same 32 bytes. The private file had mode `0600`. A separate test with two identities checked separation. | v0.1.1 maps `/dev/urandom` into the outer PRoot session so the portal can generate the first secret. |
| Background and idle | A test app continued after its window closed and started again on desktop restart. Inhibit kept X11 awake until the last request ended. | These checks concern the Linux session. Android can still suspend the host. |
| Media | A client in the VS Code Flatpak runtime received three 1280×800 frames via PipeWire 1.6.8. A single-window test covered occlusion and resizing. The paired bridge delivered microphone samples and three 640×480 camera frames. | Screen sharing requires the X11 capture helper and PipeWire overlay. The media bridge is optional. |
| Clipboard | Text and PNG passed both ways. A screen-sharing session also exchanged text. Unrelated connections were denied and closing the session revoked access. | The peer was the Linux desktop clipboard. |
| Documents and tools | Private bus tests covered document grants, revocation, conflicting edits, notifications, screenshots, color picking, dynamic launchers, shortcuts and print cancellation. | Copies cannot reproduce every FUSE behavior. No physical print job was submitted. |

### Optional backends

| Feature | Evidence | Still unverified |
| --- | --- | --- |
| InputCapture | On the phone, a libei client in the Calculator Flatpak received a synthetic pointer frame from a libeis test backend. Release and backend loss were checked. | Physical capture needs a desktop backend. Openbox alone does not supply one. |
| [Graphics](GPU-BACKENDS.md) | The v0.1.1 phone run used software fallback. An earlier WSL check read back EGL pixels via VirGL inside the GIMP runtime. | See the [later KGSL check](#v012-checks). Android VirGL and Vulkan forwarding remain unverified. |
| [USB](USB-HOST.md) | A mock bridge on a private bus exercised filtering, consent, FD transfer, duplicate requests and disconnect. | Android USB authorization and physical device I/O. |
| [Realtime, Location and GameMode](HOST-PORTALS.md) | Mock services checked thread ownership, location precision and cleanup. With a stalled bus, Settings remained available. | Real scheduling changes, performance effects and physical location data. |

## 中文摘要

同一台 ARM64 手机上，外层 Linux 桌面和内层应用分别选用 PRoot、Chroot，[四种组合](#backend-matrix)都打开了 GNOME 计算器。完整桌面回归集中在双 PRoot，另有 Flatseal、Kate、VS Code 和 Chromium 的真实窗口记录。v0.1.1 修复了外层 PRoot 缺少 `/dev/urandom` 导致的 Secret 门户首次生成密钥失败，两种内层后端均已复测。

内层 Chroot 使用独立挂载命名空间，`/app`、`/usr` 和 `/proc` 为只读。宿主进程仍可能可见。外层 Chroot 需要把挂载服务放在同一挂载命名空间，并为 Linux 配置可用的 DNS。测试中 Flatpak 使用普通应用 UID，无有效特权。测试工具经特权 Shell 降权，SELinux 域可能与直接从 Termux 启动时不同。

录屏、相机、麦克风和 Linux 双向剪贴板在手机上验证。InputCapture 使用合成事件，USB、定位、实时调度和 GameMode 使用模拟服务。v0.1.1 当时使用软件渲染。[v0.1.2 复测](#v012-checks)确认 Chromium 和 VS Code 在这台手机上使用了 KGSL，其他机型仍需验证。
