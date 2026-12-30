# 在 Android 上接入 Linux Flatpak 桌面

[中文首页](../README.zh-CN.md) · [English setup](android.md) · [构建与依赖](build.md) · [验证记录](compatibility.md)

## 构建与交付

运行包针对现有的 Linux 桌面和 Flatpak 安装。它包含启动链和桌面服务，主机仍需提供 PRoot 或准备好的 Chroot、Flatpak、会话 D-Bus、xdg-dbus-proxy、GTK 3 和 X11。只运行可信应用。共享同一 UID 的进程之间没有原版 Flatpak 的安全隔离。

GNU/Linux 同架构构建需要支持 C++17 的编译器、GNU Make、pkg-config、可静态链接的 libc、json-c、libxml2、libarchive、GTK 3、GIO Unix、X11、XScreenSaver 和 XTest 开发包。Debian 可用以下命令准备开发环境。

```sh
sudo apt install build-essential pkg-config libjson-c-dev libxml2-dev libarchive-dev \
    libgtk-3-dev libglib2.0-dev libx11-dev libxss-dev libxtst-dev zlib1g-dev
make native-runtime
make runtime-bundle
```

`build/flatpak-compat-runtime.tar.gz` 只打包运行时需要的 13 项。将 13 个 ELF 文件解包到同一个私有目录，启动器会按执行环境放置本次会话的文件。不要把本机 x86-64 包直接放进 ARM64 会话。

| 执行环境 | 运行文件 | 用途 |
| --- | --- | --- |
| 外层宿主 | flatpak-compat-broker、flatpak-compat-host、chroot-host | 组装应用文件系统，启动 PRoot 或连接已授权的 Chroot 服务，准备 DNS、证书、驱动及媒体 |
| Linux 会话 | bwrap-shim、guest-exec、glycin-compat.so、qt-tmpfile-compat.so | 转发启动参数与文件描述符，启动应用并提供可选的运行库兼容 |
| Linux 会话 | flatpak-compat-desktop、flatpak-compat-portal、flatpak-compat-spawn、flatpak-compat-media | 菜单、文件关联、门户、子进程、可选媒体伴侣 |
| Linux 会话 | flatpak-compat-gpu-probe | 在应用的 Runtime 内检测可选 VirGL 路径并校验 EGL 像素读回 |
| 宿主入口 | flatpak-compat-launch | 管理会话锁、D-Bus、X11、Openbox、PulseAudio、媒体伴侣、子进程和退出清理 |

外层 Android 与内层 Linux 的加载器可能不同。交叉构建时让编译器和 pkg-config 指向目标 sysroot。先在独立输出目录构建 Linux 程序，另建使用静态 json-c、libarchive 和 zlib 的宿主程序。部分发行版静态 libarchive 还需通过 `ARCHIVE_LIBS` 补足其依赖。用 `readelf -l` 检查静态宿主程序没有 INTERP 段。宿主工具在 Linux 内有单独的媒体副本，打包时自动改名。

```sh
make native-guest NATIVE_DIR=build/linux-arm64
make native-static-host HOST_DIR=build/host-arm64
make pack-runtime NATIVE_DIR=build/linux-arm64 HOST_DIR=build/host-arm64 \
    BUNDLE=build/android/android-code.tar.gz
```

已有的 ARM64 交叉构建使用 aarch64-linux-gnu-gcc/g++ 11 和 Ubuntu Jammy ARM64 目标库。Linux 侧动态链接 GTK 3、GLib、libxml2、libarchive 等，json-c 静态链接。启动器、宿主 Broker、宿主工具、chroot-host 和 guest-exec 使用静态 ELF。提供静态文件不会自行启动特权服务。

## 现有 Android 会话

从 [v0.1.2 发布页](https://github.com/OneFeiFan/flatpak-on-android/releases/tag/v0.1.2)下载 `android-code.tar.gz` 和 `SHA256SUMS`，在下载目录执行 `sha256sum -c SHA256SUMS --ignore-missing`，确认 `android-code.tar.gz` 校验通过。也可以按 [ARM64 构建说明](build.md#arm64-for-android)自行打包。把压缩包放在手机的 Download 目录。

## 安装与升级

退出旧桌面，在 Termux 中使用普通应用 UID 执行以下命令。将 `state` 换成原来的路径，保留已有的应用、权限配置和密钥。若 Linux 根目录另存，检查和启动时都要带上相同的 `--session` 参数。

```sh
umask 077
state="$HOME/fpc"
prefix="$HOME/.local/lib/fpc"
stage=$(mktemp -d "$HOME/fpc-install.XXXXXX")
tar -xzf /sdcard/Download/android-code.tar.gz -C "$stage" &&
    "$stage/flatpak-compat-launch" install --prefix="$prefix"
launch="$prefix/current/flatpak-compat-launch"
"$launch" doctor --state="$state"
```

安装目录由当前用户持有，权限为 0700。安装器检查 13 个文件的执行权限和 ELF 标识，全部复制完成后才切换 `current` 链接。升级时用新包重复操作。旧版保留在输出的 `previous` 路径下。需要回退时，先退出桌面，再用该目录中的启动器指定原来的 `--state`。应用、配置和密钥放在状态目录中。

检查时带上准备启用的选项，比如 `--audio`、`--linux-screencast`。看到 `error` 时先处理对应项。`optional` 表示可选能力缺失。`required_failures=0` 表示静态检查通过，动态库能否加载、后端能否连接和 GPU 能否工作要在启动时确认。

```sh
"$launch" desktop --installed --state="$state"
```

正式入口 `flatpak-compat-launch` 直接启动所需进程。菜单、音频管理和门户均不调用项目的 Python 或 Shell 实现。启动器不负责安装发行版、下载依赖或安装 Flatpak 应用。

- 状态目录默认包含 `session/`、`installed/flatpak/`、应用配置、`desktop-config/` 和 `desktop-data/`。使用 `--session=/绝对路径` 可指定其他已准备好的 Linux 根目录。状态目录使用不含空格、冒号和感叹号的短路径，避免超过 Unix socket 长度限制。启动器使用 `desktop.lock` 和独立会话目录，日志在 `desktop-logs/`。
- 真机验收使用独立的 `--state`，同时传入 `--session` 与 `--profiles-from`。后者只接入已有 Flatpak 安装目录，应用主目录、桌面配置、关联和授权保存在临时状态中。用于验证时不要在共享的安装目录执行安装、卸载或更改权限。普通运行无需 `--profiles-from`。
- 运行中用同一组路径参数并在末尾添加 `--exec /usr/bin/gio mime text/plain` 可查看桌面文件关联。用 `--exec /usr/bin/openbox --exit` 或桌面菜单的退出项结束会话。
- 内层使用 Chroot 时，授权的 `chroot-host` 需要看得到外层桌面的挂载源。先在外层桌面所在的挂载命名空间启动服务，再降权运行桌面。若 Chroot 内域名解析失败，检查 `/etc/resolv.conf` 是否只指向未运行的本地解析服务。详见[四种组合的验证记录](compatibility.md#backend-matrix)。
- 外层为已配置的 Chroot 时，在内部用 `--prepared-chroot` 和应用 UID 运行，需要可用的 X11、DISPLAY 和属于该 UID、模式为 0700 的空临时目录 `/work`。用 `--app-backend=proot|chroot|auto` 选择内层后端，Chroot 还需配置 `--chroot-socket=路径`。
- 可用 `--gpu-bundle=路径` 指定可选驱动包。未指定时查找安装目录上一级的 `android-gpu.tar.gz`。没有可用驱动时用软件渲染。
- 媒体伴侣打开后由用户授权，在普通应用私有目录将配对码保存到权限 0600 的文件，通过 `--android-media=文件绝对路径` 传入。仅使用本机回环连接。需要宿主提供 Termux:X11 的 loader.apk、PRoot、dbus-daemon，音频还需 pulseaudio、pactl、paplay。录音客户端连接时才开启麦克风转发。启动器用 `pactl subscribe` 监听录音客户端的变化，定期核对录音源以补偿丢失的事件。门户通过进程内异步请求获取伴侣电源状态。
- 曾有 Android 17 设备 拒绝加载所有者可写的 `libXlorie.so`。加载期间启动器用已打开的文件描述符暂时收紧应用自有库的写权限，X11 socket 就绪或启动失败时恢复。异常断电或 SIGKILL 无法执行恢复。实机测试中已确认权限恢复为原始的 0600。
- 测试目录中的 Python 脚本仅用于开发与测试。启动器和音频管理不依赖它们。

首次部署先确认 `$PREFIX/libexec/termux-x11/loader.apk` 与 `$PREFIX/bin/proot` 存在，按[构建说明](build.md#guest-preparation)准备 Debian 会话、GTK 和桌面依赖。默认主安装位于 `$state/installed/flatpak`。普通发行版的其他用户安装需要单独接入。看到 `desktop_installed_ready=1` 后在 Termux:X11 中打开 Openbox 菜单。桌面使用 Openbox、Dunst、PermissionStore 和独立会话总线。选配功能需要对应后端。

| 启动选项 | 依赖与功能 |
| --- | --- |
| desktop --installed | 自动索引已安装应用，启用文件关联、文档交接、通知、后台授权、自启动、Secret 和 Spawn |
| --linux-portal-tools | 文件管理器和 xdg-desktop-portal-gtk，提供打印后端、动态启动器和全局快捷键 |
| --linux-screencast | 私有 PipeWire 和 fpc-x11-stream，使用更新过的 screencast 依赖包才能取得窗口列表修复 |
| --linux-remote-clipboard | GTK X11 剪贴板。键鼠控制另外需要 libXtst.so.6 和 XTEST 扩展 |
| --audio | 宿主 PulseAudio。麦克风、摄像头和 Android 电源状态还依赖另行配置的媒体伴侣 |

### Chroot 重启排查

外层 Chroot 支持本地 `DISPLAY=:0`、`:0.0` 和 `:1.2` 等写法。显示号决定套接字，例如 `:1.2` 使用 `/tmp/.X11-unix/X1`，应用仍收到屏幕号 2。

首次启动请提供独立的空目录 `/work`，权限为 0700，持久状态放在其他路径。正常退出后目录应恢复为空。异常退出后用原状态路径重启，等待新进程输出 `desktop_installed_ready=1`。旧的 `desktop.active` 可能仍在，单凭这个文件无法判断服务是否就绪。

| 提示 | 处理方式 |
| --- | --- |
| `/work is busy` 或桌面服务仍在运行 | 等待原会话退出，确认没有其他桌面使用同一个工作目录 |
| `unrecognized /work content` | 先保留原目录，检查提示中的文件，另行提供空的工作目录 |
| `missing local X11 socket` | 核对显示号，确认外层提供了对应的本地 X11 套接字 |

启动器只自动清理带有匹配标记、目录结构已知且没有活动服务的会话。对 v0.1.1 遗留的 `system.conf` 和 `session.conf`，只有在目录中只剩此类文件且内容、属主和权限都符合预期时才清理。无需手动清空 `/work`。

## 菜单、默认应用和打开方式

从 Openbox 右键菜单的 **Flatpak Applications** 启动应用或刷新目录。索引读取各安装目录的 active 导出，保留本地化名称、图标、启动参数和 MIME 关联。更新在新目录完成后再切换。默认应用由 GIO 保存在当前 Linux 桌面的 `$XDG_CONFIG_HOME/mimeapps.list`，刷新不会清空选择。

在另一个宿主终端设置相同的 `launch` 和 `state` 变量后，运行 `"$launch" --state="$state" --exec /usr/bin/gio open /work/linux-files/sample.txt`。请先准备该文件，并保持桌面运行。外层 PRoot 会返回打开请求的退出码，调用方退出后应用仍可继续启动。失败时检查 `$state/desktop-logs/open.log`。这个处理适用于直接调用的 `gio open`、`xdg-open` 和 `flatpak-compat-desktop choose`。

在本会话终端中可执行以下操作。先将示例路径换成共享目录中存在的文件。

```sh
desktop=/work/broker/flatpak-compat-desktop
"$desktop" refresh
gio mime text/plain
"$desktop" choose "/work/linux-files/sample.txt"
gio open "/work/linux-files/sample.txt"
```

选择器中的 **Use as the default for this file type** 决定是否持久化本次选择。通过 OpenURI、OpenFile 或 OpenDirectory 交接时复用 Linux 桌面处理器。支持本地文件和应用声明的 URI 协议。共享目录以外的文件按文档目录和应用身份检查，写回前检查源文件变化。文件副本不能提供 FUSE Documents 的全部语义。这里不修改 Android 的默认应用或分享菜单。

## 权限、文件交接和桌面门户

### 权限与应用启动

- 在已有可写会话的启动命令上加 `--flatseal=installed`，从菜单打开已安装的 Flatseal 可管理主安装目录。若部署沿用分开的旧配置，可将 `installed` 换成会话中实际存在的 `calculator`、`vscode`、`kate`、`chromium` 或 `flatseal`。只把目标的 app 目录、overrides 目录及 PermissionStore 访问交给 Flatseal。另用 `--profiles-from` 时仅在外层 PRoot 配合 `--private-overrides` 允许管理。用独立的 `--state` 保存每个安装的覆盖设置，复用源的 app、runtime、repo 和 exports。新配置不复制源 overrides，也不把管理操作写回源 overrides。不要用此模式安装或更新共享应用。PRoot 的只读映射并非安全边界。
- 菜单、文件关联、动态启动器和自启动在每次运行前检查该安装的用户级 `overrides/global` 及 `overrides/应用ID`。有显式选择时移除冲突的兼容默认值，交给 Flatpak 合并。X11、PulseAudio、环境变量、共享目录、会话总线和 GPU 探针各自受对应配置影响。关闭 X11 可能导致图形应用无法显示。宿主缺少的设备和服务不会因授予权限而出现。
- 需要清除宿主挂载的兼容规则只重放 `/work/linux-files` 内显式指定的路径和拒绝项。拒绝通过符号链接把授权扩到目录外。显式关闭会话总线直连、宿主不可用的 socket 和原有设备限制仍然生效。此处没有实现原版 Flatpak 的安全隔离。
- 根据运行时元数据为 KDE Platform 应用接入 Qt 临时文件兼容库。对于来自 Chromium BaseApp、主命令为 chromium 或 chromium-browser 的应用，复用浏览器图形参数。原有 Kate 和 Chromium 仍有兼容规则，VS Code 保留专用命令和启动参数。这些设置不自动扩展到其他 Electron 应用。

### 持久文档与子进程

- 在 Linux 文件选择器勾选 **Remember access**，下次启动时按应用恢复授权文件的副本。允许编辑时才写回。原文件被替换、修订不符或路径改为符号链接时跳过恢复。再次打开文件选择器可用 **Revoke remembered file access** 撤销该应用的持久授权，含不能恢复的记录。撤权会取消待写回的修改，已经读取的内容和已打开的描述符无法收回。
- Documents 支持 `GetMountPoint`、`Add`、`Delete` 和 `RevokePermissions` 的受限子集。已登记的应用可导入普通文件的 O_PATH 描述符，取得和删除自己的临时快照。允许复用已授权的副本，持久授权必须通过用户选择。没有 FUSE 目录树或跨应用任意转授。
- Spawn 新增 `unset-env`、共享 PID 通知和同线程子进程回收。共享宿主 PID 不能提供命名空间隔离。bwrap 支持 `--argv0`，`--chmod` 只作用于本次请求可写的私有暂存资源。`--size` 解析并校验参数，使用磁盘目录时会记录容量限制无法执行。

### 其他常用门户

| 接口 | 可用条件和限制 |
| --- | --- |
| MemoryMonitor | 转发 GLib 内存告警。可读 /proc/meminfo 时还按 MemAvailable 比例估算，低于 10%、6%、3% 依次提高告警级别。这些是本项目的阈值 |
| Account | 确认后分享 Linux 会话账户名和显示名，不读取 Android 账户或头像 |
| Email | 交给 Linux 的 mailto 处理器打开草稿。支持显式传入的附件，最多 12 个，合计 32 MiB。附件由邮件客户端解释，不自动发送 |
| Wallpaper | 预览确认后设置 Linux X11 桌面背景。支持 PNG/JPEG 文件描述符和内嵌数据，不读取任意宿主路径，不设置 Android 壁纸或锁屏 |
| InputCapture | 启动时传 `--input-capture-backend=org.freedesktop.impl.portal.desktop.NAME`，把 NAME 换成可信桌面后端的实际名称。后端需要在本会话总线上提供 v1 方法和 EIS。首次注册可晚于门户启动，授权绑定到实际连接，后端丢失即撤销并注销接口。Openbox 本身不提供该服务 |

上游接口见 [XDG Desktop Portal API](https://flatpak.github.io/xdg-desktop-portal/docs/api-reference)、[InputCapture 后端](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.impl.portal.InputCapture.html) 和 [Flatpak Spawn](https://github.com/flatpak/flatpak/blob/main/data/org.freedesktop.portal.Flatpak.xml)。宿主服务配置见 [HOST-PORTALS.md](HOST-PORTALS.md)。

### 可选宿主服务

启动器只接受显式提供的可信端点。Linux 宿主总线和 USB 桥仅作为参数交给门户进程，不会加入应用挂载白名单。套接字需使用绝对路径。PRoot、共享 UID 和已经挂载的宿主路径无法提供强隔离。

| 能力 | 启动参数或设置 | 无法使用时 |
| --- | --- | --- |
| [VirGL](GPU-BACKENDS.md) | `--virgl-socket=PATH` 或 `VTEST_SOCKET_NAME`，先试可用的 KGSL，再试 VirGL | 使用原软件启动命令，`--software-rendering` 可直接跳过探测 |
| [USB](USB-HOST.md) | `--usb-bridge=PATH`，需要宿主传入的设备描述符、应用声明、权限和确认 | 无桥时隐藏接口，未授权时不给设备描述符 |
| [实时调度和定位](HOST-PORTALS.md) | `--host-system-bus=PATH`，分别检查 RealtimeKit 和 GeoClue | 不注册缺少的服务，定位没有模拟数据 |
| [GameMode](HOST-PORTALS.md) | `--host-session-bus=PATH`，需要运行中的 GameMode 服务 | 不注册，应用继续按普通调度运行 |

宿主 D-Bus 握手和初始能力探测共享 1.25 秒的取消期限。服务或设备断开时注销相应接口。重新提供这些端点后可重开桌面。InputCapture 支持在本次会话中按后端的出现和消失更新注册状态。
