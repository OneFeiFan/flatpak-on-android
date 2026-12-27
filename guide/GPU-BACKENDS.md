# 图形后端选择

适用于已有 X11 桌面、普通应用 UID 和同架构 Flatpak Runtime。宿主可提供原来的 KGSL 驱动包、已经运行的 VirGL vtest 服务，或者保留纯软件配置。新路径只处理 OpenGL/GLES，不提供 Vulkan 转发。

## 使用

在启动桌面的宿主环境中，明确指定可信的同 UID 套接字。下面的路径和状态目录需换成实际值。

```sh
flatpak-compat-launch desktop --installed --state="$state" \
    --virgl-socket="$XDG_RUNTIME_DIR/virgl/vtest"
```

也可在宿主设置 `VTEST_SOCKET_NAME`。显式 `--virgl-socket` 优先。使用绝对路径，不接受符号链接形式的套接字。服务端应把端点放在私有目录里，并允许同一桌面先后建立探针和应用连接。兼容层不会安装服务、扫描全局临时目录或修改设备权限。服务重建并替换套接字后需重开桌面。

- `--software-rendering` 禁用这两条自动加速路径。Flatseal 禁用 DRI、全部设备、X11 或显式指定渲染环境时保留用户选择。拒绝 VirGL 目录或其中的探针、套接字时跳过 VirGL。
- 原有 KGSL 通过设备及应用内探测后优先。内层 Chroot 继续跳过 KGSL。若 KGSL 不可用，且配置了 VirGL 服务，改用应用 Runtime 自带的 Mesa 客户端。缺少服务、权限、探针或可用的渲染器时执行原软件启动命令。
- [Broker](../src/native-broker.cc) 记录服务端套接字的设备号与 inode，[挂载组装](../src/native-rootfs.cc) 在每次映射时重新检查。仅为显式请求本次会话只读 VirGL 目录的调用映射单个套接字。此过程不为应用额外开放显卡节点、宿主运行目录或相邻套接字。PRoot 的只读标记不提供强制隔离，仍应仅运行可信应用。

## 判断实际渲染路径

[选择器](../src/native-gpu.hh) 在目标 Flatpak Runtime 内运行 [独立探针](../src/native-gpu-probe.cc)，单次超时为 12 秒，随后额外给 1 秒退出。探针创建不映射到屏幕的 X11/EGL 窗口，先后清除为红色和绿色并校验两次像素读回。它要求渲染器名称包含 virgl，拒绝能识别的 llvmpipe、softpipe、SwiftShader 等软件实现。启动日志示例为 `FlatpakGraphics app=… backend=virgl virgl_renderer=virgl`。

[Mesa](https://docs.mesa3d.org/envvars.html) 通过软件加载入口选择 [virpipe 客户端](https://github.com/termux/termux-packages/issues/24756)，因此应用内可以同时出现 `LIBGL_ALWAYS_SOFTWARE=1` 和 `GALLIUM_DRIVER=virpipe`。只看到通用名称 `virgl` 能证明远端路径工作，确认物理 GPU 还需查看宿主渲染服务的实际设备。启动时若应用报告丢失渲染服务器连接且异常退出，桌面可用软件配置重试一次。不会因普通应用报错反复重启。

## 已有验证和复现

在 WSL 普通 UID 1000 上，使用 Xvfb、Ubuntu virgl-server 0.9.1 的 EGL 无头 GLES 模式、Flatpak 1.12.7、GIMP 的 GNOME 50 Runtime、原生 shim、Broker 和 PRoot。桌面选择器在 Runtime 内完成读回，选择 `backend=virgl`。后续用命令覆盖检查应用环境。将端点换成无服务监听的残留套接字后，选择器退回软件，应用命令执行成功，没有收到 virpipe 或 vtest 变量。没有启动 GIMP 图形编辑器。WSL 对 Xvfb 文件套接字缺失发出警告，实际连接与读回成功。另已编译 ARM64 探针。未在 Android 或真实内层 Chroot 验证 VirGL。

在安装开发依赖的 Linux 中，可从项目根目录运行以下定向检查。前两条测试入口分别检查临时目录、套接字和授权策略，以及断线回退。最后一条需事先配置宿主的 `VTEST_SOCKET_NAME`。实际应用环境检查应使用专门的测试安装，并选择已安装、含 X11/EGL 和 virpipe 的应用运行时。

```sh
export NATIVE_DIR="$PWD/build/native"
make native-runtime check-native-gpu
export PROOT="$(command -v proot)"
export FPC_TEST_FLATPAK_DIR="$HOME/.local/share/flatpak" FPC_TEST_FLATPAK_ID=org.gimp.GIMP
bash tests/native-gpu-check.sh --offline
bash tests/native-gpu-check.sh --live
```
