# Flatpak on Android

[English](README.md) · [中文主页](https://onefeifan.github.io/flatpak-on-android/zh/) · [桌面部署](guide/NATIVE-DESKTOP.md) · [兼容性记录](guide/compatibility.md) · [参与开发](CONTRIBUTING.md)

**让 Android 上已有的 Linux 环境支持 Flatpak。** 请先用 PRoot 或 Chroot 搭建 Linux 桌面，配置 Termux:X11 等 X11 显示服务，并在 Linux 环境内安装 Flatpak。

当 Bubblewrap 无法创建所需的命名空间时，这套 C/C++ 兼容层帮助 `flatpak run` 启动可信应用，并接入文件选择、桌面通知等 Linux 桌面门户。

**只运行你信任的应用。** 应用可能与宿主共享 UID、进程、文件和网络。Flatseal 能修改权限配置，PRoot 无法强制执行其中的所有限制。请先看[安全边界](SECURITY.md)。

## 可以做什么

- 在 Openbox 菜单查看应用图标，设置默认应用，通过「打开方式」选择其他程序。
- 通过 Linux 桌面门户选文件、发通知、管理后台运行、共享屏幕和使用远程剪贴板。缺少 FUSE 时，文档交接使用受限副本。
- 在应用运行时内探测 KGSL 和 VirGL，无法使用时回退软件渲染。
- 按宿主能力接入 USB、定位、实时调度和 GameMode。[验证记录](guide/compatibility.md)区分了手机实测、WSL 测试和模拟服务。

应用和匹配的 Flatpak 运行时需另行安装。项目不包含 Linux 发行版镜像、应用商店、应用包或 GPU 驱动。正式启动链不依赖项目里的 Python 或 Shell 脚本。

## 在 ARM64 手机上使用

[v0.1.2](https://github.com/OneFeiFan/flatpak-on-android/releases/tag/v0.1.2) 新增原生安装器和 `doctor` 启动前检查，修复了 Chroot 重启失败、`gio open` 返回后应用窗口未打开的问题。[本版真机记录](guide/compatibility.md#v012-checks)还包括一台 Adreno 设备上的 KGSL 加速验证。

1. 从发布页下载 `android-code.tar.gz` 和 `SHA256SUMS`，在下载目录执行 `sha256sum -c SHA256SUMS --ignore-missing`，确认输出包含 `android-code.tar.gz: OK`。
2. 按[部署手册](guide/NATIVE-DESKTOP.md)把包内 13 个 ARM64 文件解压到新的私有目录，沿用已有的 Linux 环境和 Flatpak 安装目录。
3. 初次使用建议内外层都选 PRoot。已有 Chroot 环境时，先看[四种组合的实测结果](guide/compatibility.md#backend-matrix)，再选择应用后端。

在一台 ARM64 手机上，四种组合都能启动 GNOME 计算器。我们还在双 PRoot 环境中验证了桌面和门户功能，Flatseal、Kate、VS Code 和 Chromium 均能打开窗口。

## 在 Linux 上构建

在 Ubuntu 22.04 安装[开发依赖](guide/build.md)后执行下列命令。

```sh
git clone https://github.com/OneFeiFan/flatpak-on-android.git
cd flatpak-on-android
make -j2 runtime-bundle
build/native/flatpak-compat-launch --help
bash tests/check-package.sh
```

产物为 `build/flatpak-compat-runtime.tar.gz`，包含 13 个当前架构的 ELF 文件。在 x86-64 电脑上直接构建得到的是 x86-64 版本。手机部署请看 [ARM64 构建](guide/build.md#arm64-for-android)和[中文部署手册](guide/NATIVE-DESKTOP.md)。

## 从哪里开始

| 你想做的事 | 入口 |
| --- | --- |
| 准备桌面、运行应用、修改打开方式 | [原生 Linux 桌面](guide/NATIVE-DESKTOP.md) |
| 判断应用是否用上 GPU | [图形后端](guide/GPU-BACKENDS.md) |
| 接入已授权的 USB 设备 | [USB 桥](guide/USB-HOST.md) |
| 接入定位、实时调度和游戏模式 | [Linux 宿主服务](guide/HOST-PORTALS.md) |
| 反馈设备差异、提交代码 | [报告问题](https://github.com/OneFeiFan/flatpak-on-android/issues/new?template=compatibility.md) · [贡献指南](CONTRIBUTING.md) |

这是独立的社区项目，依赖 Flatpak、PRoot、Termux:X11 和 XDG Desktop Portal 接口。项目自有源码按 [MIT 许可](LICENSE)开放。[第三方组件](THIRD_PARTY.md)沿用各自的许可。
