# 可选的 USB 门户

## 使用范围

宿主提供一个已经授权的 Linux usbfs 文件描述符，指定一个 Flatpak 应用 ID，启动器将独立 Unix 套接字映射给 Linux 门户。一个桌面会话支持一个这样的桥。服务不会遍历设备、打开设备节点、申请 Android 权限或把宿主总线开放给应用。只在可信应用之间使用。PRoot 下共享 UID 的进程缺少原版沙箱隔离，私有路径、进程身份和交互确认都不能建立同等安全边界。

默认关闭。启用需要以下条件。

- 端点位于当前非 root 应用 UID 所有的私有目录，使用绝对路径和模式 0600 的 Unix `SOCK_SEQPACKET`。宿主端校验 `SO_PEERCRED`、启动器 PID 与父子进程关系、启动器可执行文件名和门户命令名。仅接受首次连接。门户端校验套接字类型、模式、所有者、对端 UID、协议和 D-Bus 的 Unix FD 能力。
- 宿主已获得用户批准的真实 usbfs 描述符。桥检查字符设备主设备号 189、访问模式以及标准 USB 设备描述符。宿主负责 Android USB Host 的授权与打开，可参考 [UsbDeviceConnection.getFileDescriptor](https://developer.android.com/reference/android/hardware/usb/UsbDeviceConnection#getFileDescriptor())。只有宿主能把该 FD 显式继承到桥进程时才可用。现有基于 TCP 的媒体伴侣无法传递此类描述符。
- 使用可生成有效 USB 声明的 Flatpak。Broker 保存本次连接对应的 `/.flatpak-info`。门户校验代理 PID 与启动时间、应用身份及元数据中的 `[Application] name`。根据 [Flatpak 的 USB 规则](https://docs.flatpak.org/en/latest/sandbox-permissions.html#usb-portal) 读取 `[USB Devices]` 下的 `enumerable-devices` 和 `hidden-devices`，支持 `all`、`vnd:1234+dev:5678`、`cls:06:*` 和组合。隐藏规则优先。无声明、未知或格式错误均拒绝。旧版设备上使用的 Flatpak 1.14.10 缺少这一能力，不能直接沿用旧验收结果。
- Linux 桌面的 PermissionStore 必须有 `usb` 表、`usb` 项和该应用的 `yes` 权限。考虑到宿主没有提供序列号，已有匹配厂商和型号的各设备项都必须明确允许该应用。缺失、拒绝、查询失败或同型号设备项多于 8 条时拒绝。不会向应用发送序列号。即使已有许可，每次领取仍需在 Linux 对话框确认，默认取消。

## 准备与启动

在已运行的 Linux 桌面终端内，按实际应用设置总许可。使用该桌面的独立权限存储。以下命令可分别用于允许和撤销。

```sh
flatpak permission-set usb usb org.example.Reader yes
flatpak permission-set usb usb org.example.Reader no
```

在宿主的新会话中，先约定应用、已准备的 Linux 状态目录、二进制目录及私有套接字。以下是手工启动示例，假定当前独立 Bash 已从宿主获得批准的 FD 9，`SOCKET` 的父目录已建立且为当前 UID 专用的 0700 目录。外部输入必须换成真实值。示例不会为用户打开设备。不要在交互工作终端直接用 `exec` 替换当前进程。

```sh
bin="$HOME/.local/lib/fpc-native-0.1.1"
state="$PREFIX/tmp/fpc-chain-demo"
SOCKET="$state/private-usb/bridge.sock"
app=org.example.Reader
launcher_pid=$BASHPID
test ! -e "$SOCKET" || exit 1
"$bin/flatpak-compat-host" usb-bridge "$SOCKET" "$app" 9 "$launcher_pid" &
bridge_pid=$!
exec 9<&-
for ((i=0; i<100; ++i)); do
    test -S "$SOCKET" && break
    kill -0 "$bridge_pid" || exit 1
    sleep 0.05
done
test -S "$SOCKET" || exit 1
exec "$bin/flatpak-compat-launch" desktop --installed --state="$state" --usb-bridge="$SOCKET"
```

原生宿主可以按相同顺序调用 `fork` 和 `exec`。创建桥时传入父进程 PID，保留批准的 FD 供桥使用，父进程随后关闭自己的副本。套接字可用后，由同一父进程直接执行 `flatpak-compat-launch`，保持 PID。桥等待首次连接最多 120 秒。无法读取进程身份或访问映射路径时保持关闭。PRoot 将套接字映射到 `/work/host-usb.sock`，预备的 Chroot 需要在内部可直接访问该套接字。桥不会覆盖已有路径，结束时只移除自己创建的套接字。

## 应用侧与限制

接口遵循 [org.freedesktop.portal.Usb v1](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.Usb.html)。`EnumerateDevices` 和 `CreateSession` 只暴露获准设备，连接之间使用不同随机 ID。每次 `AcquireDevices` 仅接受一个已知 ID。宿主 FD 的读写模式必须与请求完全一致。只读请求不能接收读写 FD，读写请求也不能取得只读 FD。

用户同意后，原请求连接有 60 秒调用 `FinishAcquireDevices`。门户再次检查身份和授权，校验 `SCM_RIGHTS` 所得描述符的设备、inode 和模式，再通过 D-Bus 的 Unix FD 列表交付。成功只返回一个结果，`finished=true`。拒绝、过期、跨连接和重放均不会得到 FD。桥断开或发现传输异常时结束请求和会话，触发移除事件并取消接口注册。新设备须重新授权和建立新会话。

`ReleaseDevices` 或应用断连会释放门户保存的副本。已由应用领取的 FD 及其副本无法由此强行失效。宿主在桥运行期间继续持有原始授权，物理拔出和驱动行为由系统决定。

## 验收

使用独立 D-Bus、Xvfb、xdotool、真实 PermissionStore 和模拟提供端进行定向测试。测试接收普通只读临时文件作为模拟数据，同时检查正式宿主拒绝把普通文件当作 usbfs 设备。测试材料仅在开发目录。

```sh
make check-native-usb
```

WSL 已验证无后端不注册、声明缺失与隐藏优先、逐连接 ID、权限不足、取消和确认、同一 FD 从 Unix 套接字传至 D-Bus、释放、重复领取拒绝、错误模式拒收以及断开通知。未接触真实 USB 外设，未验证 Android 设备授权、实际 PRoot 进程身份可见性、真实 USB I/O 或热拔出。
