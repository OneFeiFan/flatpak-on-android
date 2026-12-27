# Linux 宿主服务与 Flatpak 门户

## 启用条件

只在已有 Linux 宿主提供相应服务时配置。宿主总线鉴权和启动查询共享 1.25 秒的取消期限，避免无响应的服务阻塞桌面。超过期限的未完成探测将跳过，恢复服务后可重开桌面。启动器接受 Unix 套接字的绝对路径。路径参数不接受整段 D-Bus 地址，也不接受 TCP 地址。

| 可选参数 | 宿主上已经运行的服务 | 应用侧接口 |
| --- | --- | --- |
| `--host-session-bus=/实际路径/bus` | `com.feralinteractive.GameMode` | [GameMode v4](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.GameMode.html) |
| `--host-system-bus=/实际路径/system_bus_socket` | `org.freedesktop.RealtimeKit1` | [Realtime v1](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.Realtime.html) |
| 同一个系统总线参数 | `org.freedesktop.GeoClue2` | [Location v1](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.Location.html) |

在现有桌面启动命令后追加需要的参数。仅使用可信 Linux 宿主的套接字。不要向应用添加访问宿主总线或其所在目录的文件权限。普通 Flatpak 应用仍通过私有桌面总线和 D-Bus 代理访问门户。兼容层的同 UID 和 PRoot 路径重映射无法构成原版 Flatpak 的安全边界。

启动时门户检查服务所有者、接口方法和属性，并要求宿主总线看到的门户进程 PID 与本地一致。未配置、无法连接、能力不匹配或服务未启动时，对应接口不注册。门户日志中的 `HostPortal` 行记录已配置接口的探测结果。运行中服务退出、易主或总线断开时，撤销相应接口并释放已登记资源。其余桌面服务继续运行。若后端恢复，重启 Linux 桌面后重新探测。服务能连接并不保证每笔请求都会获得宿主许可。

## 应用身份和具体行为

- **进程归属**。Broker 分别保存代理和应用的临时启动记录，以 PID 和内核进程启动时间标识。调度和游戏请求要求双方元数据中的应用名、Flatpak 实例 ID 匹配，还要验证目标及请求者处于该应用进程树，且仍由当前 UID 运行。记录随对应启动结束而删除。缺少有效元数据、进程已脱离受验证的进程树、PID 不可映射时拒绝请求。这里支持共享 PID 编号的环境，不翻译不同 PID 命名空间。
- **实时调度**。读取 [RealtimeKit 三项限制和两个带 PID 的调度方法](https://github.com/heftig/rtkit/blob/master/org.freedesktop.RealtimeKit1.xml)，验证线程隶属关系和请求范围后转发。仅在守护进程确认时返回成功。宿主线程资源限制与权限仍由 RealtimeKit 判断，应用应保留普通调度路径。宿主守护进程支持的单属性读取可在[官方实现](https://github.com/heftig/rtkit/blob/master/rtkit-daemon.c)核对。
- **GameMode**。提供查询、注册、注销和 Active 状态。支持整数 PID、ByPid 及 ByPIDFd 三种调用。PID 文件描述符通过 Linux fdinfo 解析，随后按归属校验并调用 [gamemoded 的普通或 ByPID 接口](https://github.com/FeralInteractive/gamemode/blob/master/daemon/gamemode-dbus.c)。桌面会话保留登记记录，若进程退出或原连接消失则尝试注销。PID 已复用时不对新进程执行注销。整数 PID 转发与检查之间仍有竞态。实际性能和调度结果依赖宿主。
- **位置权限**。每个应用的每次会话都在 Linux 桌面确认一次，拒绝时不创建 GeoClue 客户端。用户可选精度受应用请求与宿主能力的上限约束，默认最多为城市级。通过 [GeoClue Manager](https://www.freedesktop.org/software/geoclue/docs/gdbus-org.freedesktop.GeoClue2.Manager.html) 单独创建客户端。按所选精度限制坐标，并执行时间、距离过滤。粗略模式不发送海拔、速度或朝向。更新只发给建立会话的连接，关闭后停止并删除客户端。门户不保存坐标日志，不获取 Android 定位权限，也不做 IP 定位。

## 隔离验收

本轮在 WSL 的独立 Xvfb、私有应用总线和独立模拟宿主总线上执行。测试不连接实际调度、游戏或定位服务，不改变进程优先级，不采集真实坐标。

| 检查 | 结果 |
| --- | --- |
| 独立 Broker 的代理和应用记录按启动生命周期创建与清理 | 通过 |
| 缺少套接字时三个接口均隐藏，普通门户仍可用 | 通过 |
| 模拟调度限制，两类合法请求、超限、非本应用 PID、跨进程线程、错实例和后端拒绝 | 通过 |
| 模拟 GameMode 注册、重复、状态、PID 文件描述符、父子进程参数顺序和进程退出时注销 | 通过 |
| 合成位置的授权与拒绝、一次启动、粗略精度、时间与距离过滤、非所有者拒绝、关闭和停止回调 | 通过 |
| 模拟服务退出后三个接口撤销，其他门户继续运行 | 通过 |

可在 Linux 上用 `make check-native-host-portals` 构建并运行定向检查。暂停私有宿主总线的响应后，桌面 Settings 仍可用，Realtime、GameMode 和 Location 均未暴露。测试代码见 [服务与客户端](../tests/native-host-portals-check.cc)、[隔离运行入口](../tests/native-host-portals-check.sh) 和 [Broker 身份检查](../tests/native-host-portals-identity.cc)。运行入口需要构建目录中的 `flatpak-compat-portal` 和 `native-host-portals-check`，以及 dbus-run-session、dbus-daemon、gdbus、Xvfb、xauth 和 xdotool。独立身份检查使用与 Broker 相同的链接库。

上述证据限于协议和受控输入。真实 Linux 宿主的服务策略、Android 设备的可用性、最终线程调度效果、游戏帧率和实际定位精度仍未验收。
