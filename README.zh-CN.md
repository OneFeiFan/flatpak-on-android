# Flatpak on Android

[English](README.md) · [中文主页](https://onefeifan.github.io/flatpak-on-android/zh/) · [桌面部署](guide/NATIVE-DESKTOP.md) · [兼容性记录](guide/compatibility.md) · [参与开发](CONTRIBUTING.md)

在 Android 设备上用 Termux:X11 和 PRoot 运行可信的 Linux Flatpak 桌面应用，也可接入已准备好的 Chroot 环境。部分 Android 内核或应用环境无法完成 Bubblewrap 默认的命名空间设置。这个项目保留 `flatpak run` 的应用、运行时和权限解析，用 C/C++ 实现启动兼容层与 Linux 桌面门户。

**只运行你信任的应用。** 应用可能与宿主共享 UID、进程、文件和网络。Flatseal 能修改权限配置，PRoot 无法强制执行其中的所有限制。请先看[安全边界](SECURITY.md)。

## 可以做什么

- 在 Openbox 菜单查看应用图标，设置默认应用，通过「打开方式」选择其他程序。
- 通过 Linux 桌面门户选文件、发通知、管理后台运行、共享屏幕和使用远程剪贴板。缺少 FUSE 时，文档交接使用受限副本。
- 在应用运行时内探测 KGSL 和 VirGL，无法使用时回退软件渲染。
- 按宿主能力接入 USB、定位、实时调度和 GameMode。[验证记录](guide/compatibility.md)区分了手机实测、WSL 测试和模拟服务。

项目面向已有 Linux 环境和 Flatpak 安装的开发者。发行版镜像、应用商店、应用包和 GPU 驱动需另行准备。正式启动链不依赖项目里的 Python 或 Shell 脚本。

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
