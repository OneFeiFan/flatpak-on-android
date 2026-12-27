#include "native-notifications.hh"
#include "native-media.hh"
#include "native-usb-host.hh"
#include <gio/gunixoutputstream.h>
#include <functional>
#include <X11/keysym.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <X11/extensions/scrnsaver.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cmath>
#include <climits>
#include <poll.h>
#include <sys/syscall.h>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

constexpr const char *desktop = "/org/freedesktop/portal/desktop";
constexpr const char *portal = "org.freedesktop.portal.Desktop";
constexpr const char *settings = "org.freedesktop.portal.Settings";
constexpr const char *appearance = "org.freedesktop.appearance";
constexpr const char *network = "org.freedesktop.portal.NetworkMonitor";
constexpr const char *proxy = "org.freedesktop.portal.ProxyResolver";
constexpr const char *power = "org.freedesktop.portal.PowerProfileMonitor";
constexpr auto documents_path = "/org/freedesktop/portal/documents";
constexpr auto memory_monitor = "org.freedesktop.portal.MemoryMonitor";
constexpr auto account = "org.freedesktop.portal.Account";
constexpr auto email = "org.freedesktop.portal.Email";
constexpr auto wallpaper = "org.freedesktop.portal.Wallpaper";
constexpr auto input_capture = "org.freedesktop.portal.InputCapture";
constexpr auto input_impl = "org.freedesktop.impl.portal.InputCapture";
constexpr auto camera = "org.freedesktop.portal.Camera";
constexpr auto cast = "org.freedesktop.portal.ScreenCast";
constexpr auto remote = "org.freedesktop.portal.RemoteDesktop";
constexpr auto clipboard = "org.freedesktop.portal.Clipboard";
constexpr auto screenshot = "org.freedesktop.portal.Screenshot";
constexpr auto shortcuts = "org.freedesktop.portal.GlobalShortcuts";
constexpr auto launcher = "org.freedesktop.portal.DynamicLauncher";
constexpr auto background = "org.freedesktop.portal.Background";
constexpr auto secret = "org.freedesktop.portal.Secret";
constexpr auto print_iface = "org.freedesktop.portal.Print";
constexpr auto gtk_backend = "org.freedesktop.impl.portal.desktop.gtk";
constexpr auto transfer = "org.freedesktop.portal.FileTransfer";
constexpr auto trash = "org.freedesktop.portal.Trash";
constexpr const char *open_uri = "org.freedesktop.portal.OpenURI";
constexpr const char *inhibit = "org.freedesktop.portal.Inhibit";
constexpr const char *chooser = "org.freedesktop.portal.FileChooser";
constexpr const char *request = "org.freedesktop.portal.Request";
constexpr const char *session = "org.freedesktop.portal.Session";
constexpr const char *dbus = "org.freedesktop.DBus";
constexpr const char *dbus_path = "/org/freedesktop/DBus";

constexpr const char *interfaces = R"xml(
<node>
  <interface name="org.freedesktop.portal.Realtime">
    <property name="version" type="u" access="read"/>
    <property name="MaxRealtimePriority" type="i" access="read"/>
    <property name="MinNiceLevel" type="i" access="read"/>
    <property name="RTTimeUSecMax" type="x" access="read"/>
    <method name="MakeThreadRealtimeWithPID"><arg type="t"/><arg type="t"/><arg type="u"/></method>
    <method name="MakeThreadHighPriorityWithPID"><arg type="t"/><arg type="t"/><arg type="i"/></method>
  </interface>
  <interface name="org.freedesktop.portal.GameMode">
    <property name="version" type="u" access="read"/>
    <property name="Active" type="b" access="read"/>
    <method name="QueryStatus"><arg type="i"/><arg type="i" direction="out"/></method>
    <method name="QueryStatusByPid"><arg type="i"/><arg type="i"/><arg type="i" direction="out"/></method>
    <method name="QueryStatusByPIDFd"><arg type="h"/><arg type="h"/><arg type="i" direction="out"/></method>
    <method name="RegisterGame"><arg type="i"/><arg type="i" direction="out"/></method>
    <method name="RegisterGameByPid"><arg type="i"/><arg type="i"/><arg type="i" direction="out"/></method>
    <method name="RegisterGameByPIDFd"><arg type="h"/><arg type="h"/><arg type="i" direction="out"/></method>
    <method name="UnregisterGame"><arg type="i"/><arg type="i" direction="out"/></method>
    <method name="UnregisterGameByPid"><arg type="i"/><arg type="i"/><arg type="i" direction="out"/></method>
    <method name="UnregisterGameByPIDFd"><arg type="h"/><arg type="h"/><arg type="i" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Location">
    <property name="version" type="u" access="read"/>
    <method name="CreateSession"><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="Start"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <signal name="LocationUpdated"><arg type="o"/><arg type="a{sv}"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.MemoryMonitor">
    <property name="version" type="u" access="read"/>
    <signal name="LowMemoryWarning"><arg type="y"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Account">
    <property name="version" type="u" access="read"/>
    <method name="GetUserInformation"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Email">
    <property name="version" type="u" access="read"/>
    <method name="ComposeEmail"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Wallpaper">
    <property name="version" type="u" access="read"/>
    <method name="SetWallpaperURI"><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="SetWallpaperFile"><arg type="s"/><arg type="h"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.InputCapture">
    <property name="version" type="u" access="read"/>
    <property name="SupportedCapabilities" type="u" access="read"/>
    <method name="CreateSession"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="GetZones"><arg type="o"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="SetPointerBarriers"><arg type="o"/><arg type="a{sv}"/><arg type="aa{sv}"/><arg type="u"/><arg type="o" direction="out"/></method>
    <method name="Enable"><arg type="o"/><arg type="a{sv}"/></method>
    <method name="Disable"><arg type="o"/><arg type="a{sv}"/></method>
    <method name="Release"><arg type="o"/><arg type="a{sv}"/></method>
    <method name="ConnectToEIS"><arg type="o"/><arg type="a{sv}"/><arg type="h" direction="out"/></method>
    <signal name="Disabled"><arg type="o"/><arg type="a{sv}"/></signal>
    <signal name="Activated"><arg type="o"/><arg type="a{sv}"/></signal>
    <signal name="Deactivated"><arg type="o"/><arg type="a{sv}"/></signal>
    <signal name="ZonesChanged"><arg type="o"/><arg type="a{sv}"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Settings">
    <property name="version" type="u" access="read"/>
    <method name="Read"><arg type="s"/><arg type="s"/><arg type="v" direction="out"/></method>
    <method name="ReadOne"><arg type="s"/><arg type="s"/><arg type="v" direction="out"/></method>
    <method name="ReadAll"><arg type="as"/><arg type="a{sa{sv}}" direction="out"/></method>
    <signal name="SettingChanged"><arg type="s"/><arg type="s"/><arg type="v"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.NetworkMonitor">
    <property name="version" type="u" access="read"/>
    <method name="GetAvailable"><arg type="b" direction="out"/></method>
    <method name="GetMetered"><arg type="b" direction="out"/></method>
    <method name="GetConnectivity"><arg type="u" direction="out"/></method>
    <method name="GetStatus"><arg type="a{sv}" direction="out"/></method>
    <method name="CanReach"><arg type="s"/><arg type="u"/><arg type="b" direction="out"/></method>
    <signal name="changed"/>
  </interface>
  <interface name="org.freedesktop.portal.ProxyResolver">
    <property name="version" type="u" access="read"/>
    <method name="Lookup"><arg type="s"/><arg type="as" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.PowerProfileMonitor">
    <property name="version" type="u" access="read"/>
    <property name="power-saver-enabled" type="b" access="read"/>
  </interface>
  <interface name="org.freedesktop.portal.ScreenCast">
    <property name="version" type="u" access="read"/>
    <property name="AvailableSourceTypes" type="u" access="read"/>
    <property name="AvailableCursorModes" type="u" access="read"/>
    <method name="CreateSession"><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="SelectSources"><arg type="o"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="Start"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="OpenPipeWireRemote"><arg type="o"/><arg type="a{sv}"/><arg type="h" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Camera">
    <property name="version" type="u" access="read"/>
    <property name="IsCameraPresent" type="b" access="read"/>
    <method name="AccessCamera"><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="OpenPipeWireRemote"><arg type="a{sv}"/><arg type="h" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.RemoteDesktop">
    <property name="version" type="u" access="read"/>
    <property name="AvailableDeviceTypes" type="u" access="read"/>
    <method name="CreateSession"><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="SelectDevices"><arg type="o"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="Start"><arg type="o"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="NotifyPointerMotion"><arg type="o"/><arg type="a{sv}"/><arg type="d"/><arg type="d"/></method>
    <method name="NotifyPointerMotionAbsolute"><arg type="o"/><arg type="a{sv}"/><arg type="u"/><arg type="d"/><arg type="d"/></method>
    <method name="NotifyPointerButton"><arg type="o"/><arg type="a{sv}"/><arg type="i"/><arg type="u"/></method>
    <method name="NotifyPointerAxis"><arg type="o"/><arg type="a{sv}"/><arg type="d"/><arg type="d"/></method>
    <method name="NotifyPointerAxisDiscrete"><arg type="o"/><arg type="a{sv}"/><arg type="u"/><arg type="i"/></method>
    <method name="NotifyKeyboardKeycode"><arg type="o"/><arg type="a{sv}"/><arg type="i"/><arg type="u"/></method>
    <method name="NotifyKeyboardKeysym"><arg type="o"/><arg type="a{sv}"/><arg type="i"/><arg type="u"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Clipboard">
    <property name="version" type="u" access="read"/>
    <method name="RequestClipboard"><arg type="o"/><arg type="a{sv}"/></method>
    <method name="SetSelection"><arg type="o"/><arg type="a{sv}"/></method>
    <method name="SelectionRead"><arg type="o"/><arg type="s"/><arg type="h" direction="out"/></method>
    <method name="SelectionWrite"><arg type="o"/><arg type="u"/><arg type="h" direction="out"/></method>
    <method name="SelectionWriteDone"><arg type="o"/><arg type="u"/><arg type="b"/></method>
    <signal name="SelectionOwnerChanged"><arg type="o"/><arg type="a{sv}"/></signal>
    <signal name="SelectionTransfer"><arg type="o"/><arg type="s"/><arg type="u"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Screenshot">
    <property name="version" type="u" access="read"/>
    <property name="AvailableTargets" type="u" access="read"/>
    <method name="Screenshot"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="PickColor"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.GlobalShortcuts">
    <property name="version" type="u" access="read"/>
    <method name="CreateSession"><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="BindShortcuts"><arg type="o"/><arg type="a(sa{sv})"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="ListShortcuts"><arg type="o"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <signal name="Activated"><arg type="o"/><arg type="s"/><arg type="t"/><arg type="a{sv}"/></signal>
    <signal name="Deactivated"><arg type="o"/><arg type="s"/><arg type="t"/><arg type="a{sv}"/></signal>
    <signal name="ShortcutsChanged"><arg type="o"/><arg type="a(sa{sv})"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.DynamicLauncher">
    <property name="version" type="u" access="read"/>
    <property name="SupportedLauncherTypes" type="u" access="read"/>
    <method name="PrepareInstall"><arg type="s"/><arg type="s"/><arg type="v"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="RequestInstallToken"><arg type="s"/><arg type="v"/><arg type="a{sv}"/><arg type="s" direction="out"/></method>
    <method name="Install"><arg type="s"/><arg type="s"/><arg type="s"/><arg type="a{sv}"/></method>
    <method name="Uninstall"><arg type="s"/><arg type="a{sv}"/></method>
    <method name="GetDesktopEntry"><arg type="s"/><arg type="s" direction="out"/></method>
    <method name="GetIcon"><arg type="s"/><arg type="v" direction="out"/><arg type="s" direction="out"/><arg type="u" direction="out"/></method>
    <method name="Launch"><arg type="s"/><arg type="a{sv}"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Background">
    <property name="version" type="u" access="read"/>
    <method name="RequestBackground"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Secret">
    <property name="version" type="u" access="read"/>
    <method name="RetrieveSecret"><arg type="h"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Notification">
    <property name="version" type="u" access="read"/>
    <method name="AddNotification"><arg type="s"/><arg type="a{sv}"/></method>
    <method name="RemoveNotification"><arg type="s"/></method>
    <signal name="ActionInvoked"><arg type="s"/><arg type="s"/><arg type="av"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Print">
    <property name="version" type="u" access="read"/>
    <method name="PreparePrint"><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="a{sv}"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="Print"><arg type="s"/><arg type="s"/><arg type="h"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.FileTransfer">
    <property name="version" type="u" access="read"/>
    <method name="StartTransfer"><arg type="a{sv}"/><arg type="s" direction="out"/></method>
    <method name="AddFiles"><arg type="s"/><arg type="ah"/><arg type="a{sv}"/></method>
    <method name="RetrieveFiles"><arg type="s"/><arg type="a{sv}"/><arg type="as" direction="out"/></method>
    <method name="StopTransfer"><arg type="s"/></method>
    <signal name="TransferClosed"><arg type="s"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Trash">
    <property name="version" type="u" access="read"/>
    <method name="TrashFile"><arg type="h"/><arg type="u" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.OpenURI">
    <method name="OpenFile"><arg type="s"/><arg type="h"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="OpenDirectory"><arg type="s"/><arg type="h"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <property name="version" type="u" access="read"/>
    <method name="OpenURI"><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.FileChooser">
    <property name="version" type="u" access="read"/>
    <method name="OpenFile"><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="SaveFile"><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="SaveFiles"><arg type="s"/><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
  </interface>
  <interface name="org.freedesktop.portal.Inhibit">
    <property name="version" type="u" access="read"/>
    <method name="Inhibit"><arg type="s"/><arg type="u"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="CreateMonitor"><arg type="s"/><arg type="a{sv}"/><arg type="o" direction="out"/></method>
    <method name="QueryEndResponse"><arg type="o"/></method>
    <signal name="StateChanged"><arg type="o"/><arg type="a{sv}"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Request">
    <method name="Close"/>
    <signal name="Response"><arg type="u"/><arg type="a{sv}"/></signal>
  </interface>
  <interface name="org.freedesktop.portal.Session">
    <property name="version" type="u" access="read"/>
    <method name="Close"/>
    <signal name="Closed"><arg type="a{sv}"/></signal>
  </interface>
</node>
)xml";

template <typename T, auto Free> using GPtr = std::unique_ptr<T, decltype(Free)>;
using Variant = GPtr<GVariant, g_variant_unref>;
using Error = GPtr<GError, g_error_free>;
using InterfaceInfo = GPtr<GDBusNodeInfo, g_dbus_node_info_unref>;
template <typename T> using Object = GPtr<T, g_object_unref>;
using CString = GPtr<char, g_free>;
namespace fs = std::filesystem;

void fail(GDBusMethodInvocation *call, const char *kind, const char *message)
{
    const auto name = std::string("org.freedesktop.portal.Error.") + kind;
    g_dbus_method_invocation_return_dbus_error(call, name.c_str(), message);
}

void denied(GDBusMethodInvocation *call)
{
    g_dbus_method_invocation_return_dbus_error(call, "org.freedesktop.DBus.Error.AccessDenied",
                                               "Only the owning connection may use this handle");
}

std::string token(GVariant *options, const char *key)
{
    CString identifier(nullptr, g_free);
    const char *value;
    if (!g_variant_lookup(options, key, "&s", &value)) {
        identifier.reset(g_uuid_string_random());
        std::replace(identifier.get(), identifier.get() + std::char_traits<char>::length(identifier.get()), '-',
                     '_');
        value = identifier.get();
    }
    std::string result(value);
    if (result.empty() || result.size() > 1024 || !std::all_of(result.begin(), result.end(), [](unsigned char ch) {
            return g_ascii_isalnum(ch) || ch == '_';
        }))
        throw std::invalid_argument("Invalid handle token");
    return result;
}
std::string handle(const char *type, const char *sender, const std::string &id)
{
    std::string owner(sender + 1);
    std::replace(owner.begin(), owner.end(), '.', '_');
    return std::string(desktop) + '/' + type + '/' + owner + '/' + id;
}

struct Config {
    std::string host_session_bus, host_system_bus;
    std::string capture_backend;
    fs::path usb_bridge;
    fs::path root, source, work = "/work", identities, documents, notification_ids, audio;
    bool startup = false, printing = false, enforce = false, cast = false, remote = false;
    fs::path camera, status, pipewire = "/opt/fpc-pipewire";
};
struct Transfer {
    std::string owner;
    gboolean writable = false, autostop = true;
    std::vector<desk::Shared> files;
};
struct Request {
    std::string sender;
    guint registration;
    bool idle_inhibition = false;
    Object<GCancellable> cancellable{nullptr, g_object_unref};
    GtkWidget *dialog = nullptr, *writeback = nullptr, *remember = nullptr;
    std::unique_ptr<desk::Shared> file{};
    std::string uri{}, type{};
    bool private_file = false, printing = false;
    std::string stream{};
    guint timer = 0;
    std::function<void(std::string, int)> action{};
    std::vector<std::string> batch{};
    std::vector<std::pair<std::string, GtkWidget *>> choices{};
};
struct Session {
    std::string sender;
    guint registration;
};

class Portal
{
  public:
    Portal(GDBusConnection *bus, const Config &config)
        : bus_(bus), monitor_(g_network_monitor_get_default()),
          energy_(g_power_profile_monitor_dup_default(), g_object_unref), file_root_(config.root),
          source_(config.source), identities_(config.identities)
    {
        docs_.work = config.work;
        if (!config.documents.empty()) {
            docs_.root = fs::canonical(config.documents);
            desk::check(fs::is_directory(docs_.root) && !identities_.empty() && !file_root_.empty(),
                        "Document bridge needs desktop files, shared files and identities");
        }
        GError *error = nullptr;
        info_.reset(g_dbus_node_info_new_for_xml(interfaces, &error));
        if (!info_)
            throw std::runtime_error(Error(error, g_error_free)->message);
        gtk_ = gtk_settings_get_default();
        auto *schemas = g_settings_schema_source_get_default();
        if (schemas) {
            GPtr<GSettingsSchema, g_settings_schema_unref> schema(
                g_settings_schema_source_lookup(schemas, "org.gnome.desktop.interface", true),
                g_settings_schema_unref);
            if (schema && g_settings_schema_has_key(schema.get(), "color-scheme"))
                scheme_.reset(g_settings_new_full(schema.get(), nullptr, nullptr));
        }
        values_ = read_appearance();
        auto *display = gdk_display_get_default();
        if (display && GDK_IS_X11_DISPLAY(display)) {
            display_ = gdk_x11_display_get_xdisplay(display);
            int major, minor;
            if (!XScreenSaverQueryVersion(display_, &major, &minor))
                display_ = nullptr;
            else
                can_suspend_ = major > 1 || (major == 1 && minor >= 1);
        }
        for (const auto *name : {settings, network, proxy, power, open_uri, inhibit})
            registrations_.push_back(register_interface(desktop, name));
        if (!file_root_.empty()) {
            file_root_ = fs::canonical(file_root_);
            if (!fs::is_directory(file_root_))
                throw std::runtime_error("the shared file directory must exist");
            registrations_.push_back(register_interface(desktop, chooser));
            registrations_.push_back(register_interface(desktop, screenshot));
            registrations_.push_back(register_interface(desktop, trash));
            registrations_.push_back(register_interface(documents_path, transfer));
            Variant result(
                g_dbus_connection_call_sync(bus_, dbus, dbus_path, dbus, "RequestName",
                                            g_variant_new("(su)", "org.freedesktop.portal.Documents", 4U),
                                            G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr),
                g_variant_unref);
            guint owner = 0;
            if (result)
                g_variant_get(result.get(), "(u)", &owner);
            desk::check(owner == 1, "Session already has a document service");
            if (!docs_.root.empty())
                setup_documents();
        }
        autostart_ = config.startup;
        if (!identities_.empty()) {
            registrations_.push_back(register_interface(desktop, background));
            registrations_.push_back(register_interface(desktop, secret));
        }
        if (config.printing) {
            registrations_.push_back(register_interface(desktop, print_iface));
            registrations_.push_back(register_interface(desktop, launcher));
            setup_shortcuts();
        }
        if (!config.notification_ids.empty()) {
            notifications_ = std::make_unique<desk::Notifications>(bus_, config.work, config.notification_ids,
                                                                   config.audio, config.enforce);
            registrations_.push_back(register_interface(desktop, desk::notification));
        }
        setup_media(config);
        subscribe();
        setup_extra(config);
        setup_hosts(config);
        setup_usb(config.usb_bridge);
    }

    ~Portal()
    {
        stop_usb();
        stop_hosts();
        stop_extra();
        if (power_poll_)
            g_source_remove(power_poll_);
        if (clip_)
            g_signal_handlers_disconnect_by_data(clip_, this);
        while (!streams_.empty()) {
            auto key = streams_.begin()->first;
            end_stream(key);
        }
        if (shortcut_filter_)
            gdk_window_remove_filter(nullptr, shortcut_filter, this);
        while (!requests_.empty())
            close_request(requests_.begin()->first);
        while (!sessions_.empty())
            close_session(sessions_.begin()->first);
        if (timer_)
            g_source_remove(timer_);
        g_dbus_connection_signal_unsubscribe(bus_, owners_);
        for (const auto registration : registrations_)
            g_dbus_connection_unregister_object(bus_, registration);
        g_signal_handlers_disconnect_by_data(monitor_, this);
        g_signal_handlers_disconnect_by_data(energy_.get(), this);
        if (gtk_)
            g_signal_handlers_disconnect_by_data(gtk_, this);
        if (scheme_)
            g_signal_handlers_disconnect_by_data(scheme_.get(), this);
    }

  private:
    guint register_interface(const std::string &path, const char *name)
    {
        static const GDBusInterfaceVTable callbacks{dispatch, property, nullptr, {nullptr}};
        GError *error = nullptr;
        const auto registration = g_dbus_connection_register_object(
            bus_, path.c_str(), g_dbus_node_info_lookup_interface(info_.get(), name), &callbacks, this, nullptr,
            &error);
        if (!registration)
            throw std::runtime_error(Error(error, g_error_free)->message);
        return registration;
    }

    void subscribe()
    {
        owners_ = g_dbus_connection_signal_subscribe(bus_, dbus, dbus, "NameOwnerChanged", dbus_path, nullptr,
                                                     G_DBUS_SIGNAL_FLAGS_NONE, owner_changed, this, nullptr);
        g_signal_connect(monitor_, "network-changed", G_CALLBACK(+[](GNetworkMonitor *, gboolean, gpointer data) {
                             static_cast<Portal *>(data)->emit(nullptr, desktop, network, "changed", nullptr);
                         }),
                         this);
        const auto notify_network = +[](GObject *, GParamSpec *, gpointer data) {
            static_cast<Portal *>(data)->emit(nullptr, desktop, network, "changed", nullptr);
        };
        for (const auto *name : {"notify::network-metered", "notify::connectivity"})
            g_signal_connect(monitor_, name, G_CALLBACK(notify_network), this);
        g_signal_connect(energy_.get(), "notify::power-saver-enabled",
                         G_CALLBACK(+[](GObject *, GParamSpec *, gpointer data) {
                             static_cast<Portal *>(data)->power_changed();
                         }),
                         this);
        if (gtk_) {
            for (const auto *name : {"notify::gtk-theme-name", "notify::gtk-application-prefer-dark-theme",
                                     "notify::gtk-enable-animations"}) {
                g_signal_connect(gtk_, name, G_CALLBACK(+[](GObject *, GParamSpec *, gpointer data) {
                                     static_cast<Portal *>(data)->appearance_changed();
                                 }),
                                 this);
            }
        }
        if (scheme_) {
            g_signal_connect(scheme_.get(), "changed::color-scheme",
                             G_CALLBACK(+[](GSettings *, const gchar *, gpointer data) {
                                 static_cast<Portal *>(data)->appearance_changed();
                             }),
                             this);
        }
    }

    void emit(const char *destination, const char *path, const char *iface, const char *name, GVariant *payload)
    {
        g_dbus_connection_emit_signal(bus_, destination, path, iface, name, payload, nullptr);
    }

    static void dispatch(GDBusConnection *, const char *sender, const char *path, const char *iface,
                         const char *method, GVariant *parameters, GDBusMethodInvocation *call, gpointer data)
    {
        try {
            static_cast<Portal *>(data)->dispatch_call(sender, path, iface, method, parameters, call);
        } catch (const std::invalid_argument &error) {
            fail(call, "InvalidArgument", error.what());
        } catch (const std::exception &error) {
            fail(call, "Failed", error.what());
        }
    }

    void dispatch_call(const char *sender, const char *path, std::string_view iface, std::string_view method,
                       GVariant *parameters, GDBusMethodInvocation *call)
    {
        if (is_host_portal(iface))
            host_request(sender, iface, method, parameters, call);
        else if (iface == account || iface == email || iface == wallpaper)
            extra_request(sender, iface, method, parameters, call);
        else if (iface == input_capture)
            capture_request(sender, method, parameters, call);
        else if (iface == cast || iface == remote || iface == camera || iface == clipboard)
            media_call(sender, iface, method, parameters, call);
        else if (iface == screenshot)
            screenshot_request(sender, method, parameters, call);
        else if (iface == launcher)
            launcher_request(sender, method, parameters, call);
        else if (iface == shortcuts)
            shortcut_request(sender, method, parameters, call);
        else if (iface == background)
            background_request(sender, parameters, call);
        else if (iface == secret)
            retrieve_secret(sender, parameters, call);
        else if (iface == print_iface)
            forward_print(sender, method, parameters, call);
        else if (iface == desk::notification)
            notifications_->handle(sender, method, parameters, call);
        else if (iface == settings)
            read_settings(method, parameters, call);
        else if (iface == network)
            network_status(method, parameters, call);
        else if (iface == proxy)
            lookup_proxy(parameters, call);
        else if (iface == open_uri)
            handle_open(sender, method, parameters, call);
        else if (iface == transfer || iface == trash)
            exchange(sender, method, parameters, call);
        else if (iface == chooser)
            choose_file(sender, method, parameters, call);
        else if (iface == inhibit)
            inhibit_call(sender, method, parameters, call);
        else if (iface == request) {
            auto found = requests_.find(path);
            if (found == requests_.end() || found->second.sender != sender)
                denied(call);
            else {
                close_request(path);
                g_dbus_method_invocation_return_value(call, nullptr);
            }
        } else if (iface == session) {
            if (owns_session(path, sender, call)) {
                close_session(path);
                g_dbus_method_invocation_return_value(call, nullptr);
            }
        }
    }

    static GVariant *property(GDBusConnection *, const char *, const char *, const char *iface, const char *name,
                              GError **, gpointer data)
    {
        auto &portal = *static_cast<Portal *>(data);
        const std::string_view interface(iface);
        if (is_host_portal(interface))
            return portal.host_property(interface, name);
        if (std::string_view(name) == "power-saver-enabled")
            return g_variant_new_boolean(portal.power_saving());
        if (interface == email)
            return g_variant_new_uint32(4);
        if (interface == input_capture && std::string_view(name) == "SupportedCapabilities")
            return g_variant_new_uint32(portal.capture_caps_);
        if (interface == open_uri && !portal.file_root_.empty())
            return g_variant_new_uint32(3);
        if (interface == camera && std::string_view(name) == "IsCameraPresent")
            return g_variant_new_boolean(true);
        if (interface == cast)
            return g_variant_new_uint32(std::string_view(name) == "AvailableSourceTypes" ? portal.sources_ : 3);
        if (interface == remote && std::string_view(name) == "AvailableDeviceTypes")
            return g_variant_new_uint32(portal.devices_);
        if (interface == screenshot)
            return g_variant_new_uint32(std::string_view(name) == "AvailableTargets" ? 1 : 3);
        if (interface == launcher)
            return g_variant_new_uint32(std::string_view(name) == "SupportedLauncherTypes" ? 3 : 1);
        if (interface == secret)
            return g_variant_new_uint32(2);
        if (interface == print_iface)
            return g_variant_new_uint32(3);
        if (interface == chooser)
            return g_variant_new_uint32(4);
        return g_variant_new_uint32(interface == settings                            ? 2
                                    : (interface == network || interface == inhibit) ? 3
                                                                                     : 1);
    }

    std::array<guint, 3> read_appearance() const
    {
        gboolean dark = false, animations = true;
        char *theme_name = nullptr;
        if (gtk_)
            g_object_get(gtk_, "gtk-theme-name", &theme_name, "gtk-application-prefer-dark-theme", &dark,
                         "gtk-enable-animations", &animations, nullptr);
        CString theme(theme_name, g_free);
        CString preference(scheme_ ? g_settings_get_string(scheme_.get(), "color-scheme") : nullptr, g_free);
        const std::string_view scheme = preference ? preference.get() : "";
        const bool contrast = theme && (!g_ascii_strcasecmp(theme.get(), "highcontrast") ||
                                        !g_ascii_strcasecmp(theme.get(), "highcontrastinverse"));
        return {scheme == "prefer-dark"    ? 1U
                : scheme == "prefer-light" ? 2U
                                           : static_cast<guint>(dark),
                contrast, !animations};
    }

    void appearance_changed()
    {
        const auto changed = read_appearance();
        for (std::size_t i = 0; i < changed.size(); ++i) {
            if (changed[i] != values_[i])
                emit(nullptr, desktop, settings, "SettingChanged",
                     g_variant_new("(ssv)", appearance, keys_[i], g_variant_new_uint32(changed[i])));
        }
        values_ = changed;
    }

    void read_settings(std::string_view method, GVariant *params, GDBusMethodInvocation *call)
    {
        if (method == "ReadAll") {
            Variant patterns(g_variant_get_child_value(params, 0), g_variant_unref);
            GVariantIter iterator;
            const char *pattern;
            g_variant_iter_init(&iterator, patterns.get());
            bool matches = !g_variant_n_children(patterns.get());
            while (g_variant_iter_next(&iterator, "&s", &pattern)) {
                const auto view = std::string_view(pattern);
                matches |= view.empty() || view == appearance ||
                           (view.back() == '*' && std::string_view(appearance).substr(0, view.size() - 1) ==
                                                      view.substr(0, view.size() - 1));
            }
            GVariantBuilder result, values;
            g_variant_builder_init(&result, G_VARIANT_TYPE("a{sa{sv}}"));
            if (matches) {
                g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
                for (std::size_t i = 0; i < keys_.size(); ++i)
                    g_variant_builder_add(&values, "{sv}", keys_[i], g_variant_new_uint32(values_[i]));
                g_variant_builder_add(&result, "{sa{sv}}", appearance, &values);
            }
            g_dbus_method_invocation_return_value(call, g_variant_new("(a{sa{sv}})", &result));
            return;
        }
        const char *group, *key;
        g_variant_get(params, "(&s&s)", &group, &key);
        const auto found = std::find(keys_.begin(), keys_.end(), std::string_view(key));
        if (std::string_view(group) != appearance || found == keys_.end()) {
            fail(call, "NotFound", "Unknown desktop setting");
            return;
        }
        GVariant *value = g_variant_new_uint32(values_[found - keys_.begin()]);
        if (method == "Read")
            value = g_variant_new_variant(value);
        g_dbus_method_invocation_return_value(call, g_variant_new("(v)", value));
    }

    void network_status(std::string_view method, GVariant *params, GDBusMethodInvocation *call)
    {
        if (method == "CanReach") {
            const char *host;
            guint port;
            g_variant_get(params, "(&su)", &host, &port);
            if (!*host || port > 65535) {
                fail(call, "InvalidArgument", "Invalid network address");
                return;
            }
            Object<GSocketConnectable> address(g_network_address_new(host, port), g_object_unref);
            g_network_monitor_can_reach_async(
                monitor_, address.get(), nullptr,
                +[](GObject *source, GAsyncResult *result, gpointer user) {
                    Object<GDBusMethodInvocation> pending(G_DBUS_METHOD_INVOCATION(user), g_object_unref);
                    const bool reached =
                        g_network_monitor_can_reach_finish(G_NETWORK_MONITOR(source), result, nullptr);
                    g_dbus_method_invocation_return_value(pending.get(), g_variant_new("(b)", reached));
                },
                g_object_ref(call));
            return;
        }
        const bool available = g_network_monitor_get_network_available(monitor_);
        const bool metered = g_network_monitor_get_network_metered(monitor_);
        const guint connectivity = g_network_monitor_get_connectivity(monitor_);
        GVariant *value;
        if (method == "GetStatus") {
            GVariantBuilder values;
            g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&values, "{sv}", "available", g_variant_new_boolean(available));
            g_variant_builder_add(&values, "{sv}", "metered", g_variant_new_boolean(metered));
            g_variant_builder_add(&values, "{sv}", "connectivity", g_variant_new_uint32(connectivity));
            value = g_variant_new("(a{sv})", &values);
        } else if (method == "GetConnectivity")
            value = g_variant_new("(u)", connectivity);
        else
            value = g_variant_new("(b)", method == "GetAvailable" ? available : metered);
        g_dbus_method_invocation_return_value(call, value);
    }

    static void lookup_proxy(GVariant *parameters, GDBusMethodInvocation *call)
    {
        const char *uri;
        g_variant_get(parameters, "(&s)", &uri);
        if (!g_uri_peek_scheme(uri)) {
            fail(call, "InvalidArgument", "Expected an absolute URI");
            return;
        }
        g_proxy_resolver_lookup_async(
            g_proxy_resolver_get_default(), uri, nullptr,
            +[](GObject *source, GAsyncResult *result, gpointer user) {
                Object<GDBusMethodInvocation> pending(G_DBUS_METHOD_INVOCATION(user), g_object_unref);
                GError *error = nullptr;
                GPtr<char *, g_strfreev> proxies(
                    g_proxy_resolver_lookup_finish(G_PROXY_RESOLVER(source), result, &error), g_strfreev);
                if (proxies)
                    g_dbus_method_invocation_return_value(pending.get(), g_variant_new("(^as)", proxies.get()));
                else
                    g_dbus_method_invocation_return_gerror(pending.get(), Error(error, g_error_free).get());
            },
            g_object_ref(call));
    }

    void power_changed()
    {
        GVariantBuilder values;
        g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&values, "{sv}", "power-saver-enabled", g_variant_new_boolean(power_saving()));
        emit(nullptr, desktop, "org.freedesktop.DBus.Properties", "PropertiesChanged",
             g_variant_new("(sa{sv}@as)", power, &values, g_variant_new_strv(nullptr, 0)));
    }

    std::string create_request(const char *sender, GVariant *options, GDBusMethodInvocation *call)
    {
        const auto path = handle("request", sender, token(options, "handle_token"));
        if (requests_.count(path)) {
            fail(call, "Exists", "A request already uses this handle");
            return {};
        }
        const auto registration = register_interface(path, request);
        requests_.emplace(path, Request{sender, registration});
        return path;
    }

    void response(const std::string &path, const std::string &sender, guint code, GVariant *values = nullptr)
    {
        if (!values)
            values = g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0);
        emit(sender.c_str(), path.c_str(), request, "Response", g_variant_new("(u@a{sv})", code, values));
    }

    void close_request(std::string path)
    {
        const auto found = requests_.find(path);
        if (found == requests_.end())
            return;
        auto value = std::move(found->second);
        requests_.erase(found);
        cancel_location_request(path);
        cancel_capture_request(path);
        cancel_usb_request(path);
        g_dbus_connection_unregister_object(bus_, value.registration);
        if (!value.stream.empty()) {
            auto stream = streams_.find(value.stream);
            if (stream != streams_.end() && !stream->second->request.empty()) {
                stream->second->request.clear();
                if (stream->second->camera)
                    end_stream(value.stream);
                else
                    close_session(value.stream);
            }
        }
        if (value.timer)
            g_source_remove(value.timer);
        if (value.printing)
            g_dbus_connection_call(bus_, gtk_backend, path.c_str(), "org.freedesktop.impl.portal.Request", "Close",
                                   nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr, nullptr);
        if (value.cancellable)
            g_cancellable_cancel(value.cancellable.get());
        if (value.dialog) {
            g_signal_handlers_disconnect_by_data(value.dialog, this);
            gtk_widget_destroy(value.dialog);
        }
        if (value.idle_inhibition && --inhibitors_ == 0)
            set_saver(false);
    }

    void finish(std::string path, guint code, GVariant *data = nullptr)
    {
        auto it = requests_.find(path);
        if (it == requests_.end()) {
            if (data)
                g_variant_unref(data);
            return;
        }
        auto owner = it->second.sender;
        close_request(path);
        response(path, owner, code, data);
    }

#include "native-document-portal.inc"
#include "native-portal-tools.inc"
#include "native-portal-media.inc"
#include "native-portal-extra.inc"
#include "native-portal-host.inc"
#include "native-portal-usb.inc"

    void background_request(const char *sender, GVariant *params, GDBusMethodInvocation *call)
    {
        const auto identity = desk::identity(bus_, identities_, sender);
        auto app = desk::application(identity);
        if (app.empty()) {
            fail(call, "NotAllowed", "Registered Flatpak required");
            return;
        }
        Variant opts(g_variant_get_child_value(params, 1), g_variant_unref);
        const char *parent, *reason = "";
        g_variant_get_child(params, 0, "&s", &parent);
        g_variant_lookup(opts.get(), "reason", "&s", &reason);
        auto destination = desk::startup_path(docs_.work, app);
        auto desired = desk::record();
        gboolean startup = false;
        bool was = false, offer = false, withdraw = false;
        if (autostart_ && g_variant_lookup(opts.get(), "autostart", "b", &startup)) {
            auto current = fs::exists(destination) ? desk::load(destination) : desk::record();
            bool have = json_object_object_get(current.get(), "source");
            auto profile = desk::get(desk::load(docs_.work / "app-activations" / (app + ".json")), "profile");
            auto meta = desk::keyfile(identity.string() + ".flatpak-info");
            auto deployment = desk::take(g_key_file_get_string(meta.get(), "Instance", "app-path", nullptr));
            if (!desk::within(fs::path(deployment).lexically_normal(), fs::path(profile) / "flatpak/app" / app)) {
                denied(call);
                return;
            }
            bool same = have && desk::get(current, "profile") == profile;
            if (startup) {
                desk::Args args;
                Variant command(g_variant_lookup_value(opts.get(), "commandline", G_VARIANT_TYPE_STRING_ARRAY),
                                g_variant_unref);
                if (command)
                    for (gsize i = 0; i < g_variant_n_children(command.get()); ++i) {
                        const char *s;
                        g_variant_get_child(command.get(), i, "&s", &s);
                        args.emplace_back(s);
                    }
                try {
                    desk::validate_cmd(args);
                } catch (const std::exception &e) {
                    throw std::invalid_argument(e.what());
                }
                gboolean activate = false;
                g_variant_lookup(opts.get(), "dbus-activatable", "b", &activate);
                desk::put(desired, "profile", profile);
                desk::put(desired, "commandline", args);
                desk::put(desired, "source", "portal");
                desk::boolean(desired, "enabled", true);
                desk::boolean(desired, "dbus", activate);
                bool user = same && desk::get(current, "source") == "user";
                was = (user && desk::flag(current, "enabled")) || json_object_equal(current.get(), desired.get());
                offer = !user && !was;
            } else
                withdraw = same && desk::get(current, "source") == "portal";
        }
        auto path = create_request(sender, opts.get(), call);
        if (path.empty())
            return;
        auto &state = requests_.at(path);
        auto permission = desk::permission_value(bus_, "background", "background", app);
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        if (withdraw) {
            std::error_code ec;
            fs::remove(destination, ec);
            if (ec) {
                finish(path, 2);
                return;
            }
        }
        state.action = [this, app, destination, was, permission,
                        desired = std::shared_ptr<json_object>(desired.release(), json_object_put)](
                           std::string path, int code) {
            if (code != GTK_RESPONSE_ACCEPT && code != GTK_RESPONSE_REJECT) {
                finish(path, 1);
                return;
            }
            bool allowed = permission == "yes" || code == GTK_RESPONSE_ACCEPT;
            if (permission.empty()) {
                const char *values[] = {allowed ? "yes" : "no", nullptr};
                constexpr auto store = "org.freedesktop.impl.portal.PermissionStore";
                Variant r(g_dbus_connection_call_sync(
                              bus_, store, "/org/freedesktop/impl/portal/PermissionStore", store, "SetPermission",
                              g_variant_new("(sbss^as)", "background", true, "background", app.c_str(), values),
                              nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr),
                          g_variant_unref);
                if (!r) {
                    finish(path, 2);
                    return;
                }
            }
            auto *toggle = requests_.at(path).writeback;
            bool active = was;
            if (allowed && code == GTK_RESPONSE_ACCEPT && toggle &&
                gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(toggle))) {
                desk::save(destination, json_object_to_json_string(desired.get()));
                active = true;
            }
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&b, "{sv}", "background", g_variant_new_boolean(allowed));
            g_variant_builder_add(&b, "{sv}", "autostart", g_variant_new_boolean(allowed && active));
            finish(path, 0, g_variant_builder_end(&b));
        };
        if (permission == "no" || (permission == "yes" && !offer)) {
            auto action = state.action;
            action(path, permission == "yes" ? GTK_RESPONSE_ACCEPT : GTK_RESPONSE_REJECT);
            return;
        }
        state.dialog =
            gtk_dialog_new_with_buttons("Allow Linux background activity", nullptr, GTK_DIALOG_MODAL, "_Deny",
                                        GTK_RESPONSE_REJECT, "_Allow", GTK_RESPONSE_ACCEPT, nullptr);
        auto *box = gtk_dialog_get_content_area(GTK_DIALOG(state.dialog));
        gtk_container_set_border_width(GTK_CONTAINER(box), 12);
        auto text = app + " wants to keep running after its windows close.\n\n" +
                    desk::take(g_utf8_substring(reason, 0, std::min<glong>(256, g_utf8_strlen(reason, -1))));
        auto *label = gtk_label_new(text.c_str());
        gtk_label_set_line_wrap(GTK_LABEL(label), true);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 58);
        gtk_container_add(GTK_CONTAINER(box), label);
        if (offer) {
            state.writeback = gtk_check_button_new_with_label("Start this app when the Linux desktop opens");
            gtk_box_pack_start(GTK_BOX(box), state.writeback, false, false, 8);
        }
        present(path, parent);
    }

    using Callback = std::pair<Portal *, std::string>;
    void retrieve_secret(const char *sender, GVariant *params, GDBusMethodInvocation *call)
    {
        auto app = desk::application(desk::identity(bus_, identities_, sender));
        if (app.empty()) {
            fail(call, "NotAllowed", "Registered Flatpak required");
            return;
        }
        int index;
        g_variant_get_child(params, 0, "h", &index);
        desk::Fd output(desk::Shared::extract(call, index));
        if ((fcntl(output.n, F_GETFL) & O_ACCMODE) == O_RDONLY)
            throw std::invalid_argument("Writable descriptor required");
        const auto dir = docs_.work / "permission-data/secrets";
        fs::create_directories(dir.parent_path());
        if (mkdir(dir.c_str(), 0700) && errno != EEXIST)
            throw std::runtime_error("Cannot create secret directory");
        desk::check(!fs::is_symlink(dir) && fs::is_directory(dir), "Invalid secret directory");
        auto file = dir / app;
        std::array<char, 33> secret{};
        if (!fs::exists(fs::symlink_status(file))) {
            desk::Fd random(open("/dev/urandom", O_RDONLY | O_CLOEXEC));
            desk::check(read(random.n, secret.data(), 32) == 32, "Random source unavailable");
            desk::save(file, std::string(secret.data(), 32));
        }
        desk::Fd input(open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        struct stat st {
        };
        desk::check(fstat(input.n, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
                        !(st.st_mode & 077) && read(input.n, secret.data(), secret.size()) == 32,
                    "Invalid secret file");
        Variant options(g_variant_get_child_value(params, 1), g_variant_unref);
        auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        auto &pending = requests_.at(path);
        pending.cancellable.reset(g_cancellable_new());
        pending.timer = g_timeout_add_seconds(
            5,
            +[](gpointer p) -> gboolean {
                g_cancellable_cancel(G_CANCELLABLE(p));
                return G_SOURCE_CONTINUE;
            },
            pending.cancellable.get());
        auto *stream = g_unix_output_stream_new(output.n, true);
        output.n = -1;
        auto *bytes = g_bytes_new(secret.data(), 32);
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        g_output_stream_write_bytes_async(
            stream, bytes, G_PRIORITY_DEFAULT, pending.cancellable.get(),
            +[](GObject *obj, GAsyncResult *result, gpointer data) {
                std::unique_ptr<Callback> cb(static_cast<Callback *>(data));
                auto n = g_output_stream_write_bytes_finish(G_OUTPUT_STREAM(obj), result, nullptr);
                auto it = cb->first->requests_.find(cb->second);
                if (it != cb->first->requests_.end() &&
                    it->second.cancellable.get() == g_object_get_data(obj, "request"))
                    cb->first->finish(cb->second, n == 32 ? 0 : 2);
            },
            new Callback(this, path));
        g_object_set_data_full(G_OBJECT(stream), "request", g_object_ref(pending.cancellable.get()),
                               g_object_unref);
        g_bytes_unref(bytes);
        g_object_unref(stream);
    }

    void forward_print(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
    {
        auto *files = g_dbus_message_get_unix_fd_list(g_dbus_method_invocation_get_message(call));
        if (method == "Print") {
            int index;
            g_variant_get_child(params, 2, "h", &index);
            if (!files || index < 0 || index >= g_unix_fd_list_get_length(files))
                throw std::invalid_argument("Invalid print descriptor");
        }
        auto app = desk::application(desk::identity(bus_, identities_, sender));
        Variant options(g_variant_get_child_value(params, g_variant_n_children(params) - 1), g_variant_unref);
        auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        GVariantBuilder args;
        g_variant_builder_init(&args, G_VARIANT_TYPE_TUPLE);
        g_variant_builder_add(&args, "o", path.c_str());
        g_variant_builder_add(&args, "s", app.c_str());
        for (gsize i = 0; i < g_variant_n_children(params); ++i) {
            Variant child(g_variant_get_child_value(params, i), g_variant_unref);
            g_variant_builder_add_value(&args, child.get());
        }
        auto &pending = requests_.at(path);
        pending.cancellable.reset(g_cancellable_new());
        pending.printing = true;
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        struct PrintCall {
            Portal *self;
            std::string path;
            Object<GCancellable> token;
        };
        g_dbus_connection_call_with_unix_fd_list(
            bus_, gtk_backend, desktop, "org.freedesktop.impl.portal.Print", method.data(),
            g_variant_builder_end(&args), G_VARIANT_TYPE("(ua{sv})"), G_DBUS_CALL_FLAGS_NONE, 180000, files,
            pending.cancellable.get(),
            +[](GObject *source, GAsyncResult *result, gpointer data) {
                std::unique_ptr<PrintCall> state(static_cast<PrintCall *>(data));
                Variant r(g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(source), nullptr,
                                                                          result, nullptr),
                          g_variant_unref);
                auto it = state->self->requests_.find(state->path);
                if (it == state->self->requests_.end() || state->token.get() != it->second.cancellable.get())
                    return;
                it->second.printing = false;
                guint code = 2;
                GVariant *values = nullptr;
                if (r)
                    g_variant_get(r.get(), "(u@a{sv})", &code, &values);
                state->self->finish(state->path, code, values);
            },
            new PrintCall{
                this, path,
                Object<GCancellable>(G_CANCELLABLE(g_object_ref(pending.cancellable.get())), g_object_unref)});
    }

    void handle_open(const char *sender, std::string_view method, GVariant *parameters,
                     GDBusMethodInvocation *call)
    {
        const char *parent;
        g_variant_get_child(parameters, 0, "&s", &parent);
        Variant options(g_variant_get_child_value(parameters, 2), g_variant_unref);
        gboolean ask = false;
        g_variant_lookup(options.get(), "ask", "b", &ask);
        std::string uri, type, label;
        std::unique_ptr<desk::Shared> file;
        bool private_file = false;
        if (method == "OpenURI") {
            const char *text;
            g_variant_get_child(parameters, 1, "&s", &text);
            uri = text;
            GPtr<GUri, g_uri_unref> parsed(g_uri_parse(text, G_URI_FLAGS_NONE, nullptr), g_uri_unref);
            auto scheme = parsed ? desk::take(g_ascii_strdown(g_uri_get_scheme(parsed.get()), -1)) : "";
            if (scheme.empty() || scheme == "file" ||
                ((scheme == "http" || scheme == "https") && !g_uri_get_host(parsed.get())) ||
                std::any_of(uri.begin(), uri.end(), [](unsigned char c) { return c <= ' ' || c == 127; }))
                throw std::invalid_argument("Expected a valid non-file URI");
            type = "x-scheme-handler/" + scheme;
            label = scheme + " link";
        } else {
            if (file_root_.empty()) {
                fail(call, "NotSupported", "No shared file directory");
                return;
            }
            int index;
            g_variant_get_child(parameters, 1, "h", &index);
            try {
                file = std::make_unique<desk::Shared>(call, index, file_root_, source_);
                auto target = file->path;
                if (target.empty()) {
                    desk::check(!docs_.root.empty() && method == "OpenFile", "Outside shared files");
                    auto id = desk::application(desk::identity(bus_, identities_, sender));
                    desk::copies(docs_.work, id);
                    auto name = fs::read_symlink(desk::descriptor_path(file->fd.n)).filename();
                    file->path = desk::receive(desk::copies(docs_.work, id), file->fd.n, name);
                    target = file->path;
                    private_file = true;
                }
                if (method == "OpenDirectory") {
                    auto item = desk::take(g_filename_to_uri(target.c_str(), nullptr, nullptr));
                    const char *items[] = {item.c_str(), nullptr};
                    Variant shown(g_dbus_connection_call_sync(bus_, "org.freedesktop.FileManager1",
                                                              "/org/freedesktop/FileManager1",
                                                              "org.freedesktop.FileManager1", "ShowItems",
                                                              g_variant_new("(^ass)", items, ""), nullptr,
                                                              G_DBUS_CALL_FLAGS_NONE, 2500, nullptr, nullptr),
                                  g_variant_unref);
                    if (shown) {
                        auto path = create_request(sender, options.get(), call);
                        if (path.empty())
                            return;
                        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
                        close_request(path);
                        response(path, sender, 0);
                        return;
                    }
                    if (target != file_root_)
                        target = target.parent_path();
                    ask = false;
                }
                type = desk::content_type(target);
                label = target.filename();
                uri = desk::take(g_filename_to_uri(target.c_str(), nullptr, nullptr));
            } catch (const std::invalid_argument &) {
                throw;
            } catch (const std::exception &e) {
                fail(call, "NotAllowed", e.what());
                return;
            }
        }
        auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        auto &state = requests_.at(path);
        state.file = std::move(file);
        state.uri = uri;
        state.type = type;
        state.private_file = private_file;
        Object<GAppInfo> app(ask ? nullptr : g_app_info_get_default_for_type(type.c_str(), !state.file),
                             g_object_unref);
        if (!app) {
            state.dialog = desk::app_dialog(type, label);
            parent_window(state.dialog, parent);
            g_object_set_data_full(G_OBJECT(state.dialog), "fpc-request", g_strdup(path.c_str()), g_free);
            g_signal_connect(
                state.dialog, "response", G_CALLBACK(+[](GtkDialog *dlg, gint code, gpointer data) {
                    const auto *key = static_cast<const char *>(g_object_get_data(G_OBJECT(dlg), "fpc-request"));
                    Object<GAppInfo> selected(
                        code == GTK_RESPONSE_OK ? gtk_app_chooser_get_app_info(GTK_APP_CHOOSER(dlg)) : nullptr,
                        g_object_unref);
                    static_cast<Portal *>(data)->finish_open(key, selected.get(), code != GTK_RESPONSE_OK);
                }),
                this);
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        if (app)
            finish_open(path, app.get(), false);
        else {
            gtk_widget_show_all(state.dialog);
            gtk_window_present(GTK_WINDOW(state.dialog));
        }
    }

    static void parent_window(GtkWidget *dialog, const char *parent)
    {
        if (!g_str_has_prefix(parent, "x11:"))
            return;
        auto *display = gtk_widget_get_display(dialog);
        if (!GDK_IS_X11_DISPLAY(display))
            return;
        char *end = nullptr;
        auto id = g_ascii_strtoull(parent + 4, &end, 16);
        if (!id || !end || *end)
            return;
        Object<GdkWindow> foreign(gdk_x11_window_foreign_new_for_display(display, id), g_object_unref);
        if (foreign) {
            gtk_widget_realize(dialog);
            gdk_window_set_transient_for(gtk_widget_get_window(dialog), foreign.get());
        }
    }

    void finish_open(std::string path, GAppInfo *app, bool cancelled)
    {
        auto it = requests_.find(path);
        if (it == requests_.end())
            return;
        auto &state = it->second;
        auto sender = state.sender;
        guint code = 1;
        if (!cancelled)
            try {
                desk::check(app, "Missing application");
                if (state.private_file) {
                    auto *name = g_app_info_get_id(app);
                    desk::check(name && desk::desktop_id(name), "Registered handler required");
                    auto handler = desk::load(docs_.work / "app-handlers" / name);
                    auto dest = desk::copies(docs_.work, desk::get(handler, "app"));
                    auto copy = desk::receive(dest, state.file->fd.n, state.file->path.filename());
                    state.uri = desk::take(g_filename_to_uri(copy.c_str(), nullptr, nullptr));
                } else if (state.file)
                    state.file->verify();
                desk::launch(app, state.uri, state.type, state.dialog);
                code = 0;
            } catch (const std::exception &e) {
                g_printerr("OpenURI: %s\n", e.what());
                code = 2;
            }
        close_request(path);
        response(path, sender, code);
    }

    void exchange(const char *sender, std::string_view method, GVariant *params, GDBusMethodInvocation *call)
    {
        if (method == "TrashFile") {
            int index;
            g_variant_get(params, "(h)", &index);
            bool ok = false;
            try {
                desk::Shared f(call, index, file_root_, source_, true);
                f.verify();
                if (f.path != file_root_) {
                    Object<GFile> file(g_file_new_for_path(f.path.c_str()), g_object_unref);
                    ok = g_file_trash(file.get(), nullptr, nullptr);
                }
            } catch (const std::exception &) {
            }
            g_dbus_method_invocation_return_value(call, g_variant_new("(u)", unsigned(ok)));
            return;
        }
        if (method == "StartTransfer") {
            auto count = std::count_if(transfers_.begin(), transfers_.end(),
                                       [sender](auto &t) { return t.second.owner == sender; });
            desk::check(count < 16, "Too many active transfers");
            auto key = desk::take(g_uuid_string_random());
            Variant options(g_variant_get_child_value(params, 0), g_variant_unref);
            auto &t = transfers_[key];
            t.owner = sender;
            g_variant_lookup(options.get(), "writable", "b", &t.writable);
            g_variant_lookup(options.get(), "autostop", "b", &t.autostop);
            g_dbus_method_invocation_return_value(call, g_variant_new("(s)", key.c_str()));
            return;
        }
        const char *key;
        g_variant_get_child(params, 0, "&s", &key);
        auto it = transfers_.find(key);
        if (it == transfers_.end()) {
            fail(call, "NotFound", "Unknown transfer");
            return;
        }
        auto &t = it->second;
        if (method != "RetrieveFiles" && t.owner != sender) {
            fail(call, "NotAllowed", "Transfer belongs to another sender");
            return;
        }
        if (method == "AddFiles") {
            Variant indices(g_variant_get_child_value(params, 1), g_variant_unref);
            auto n = g_variant_n_children(indices.get());
            if (!n || n + t.files.size() > 128)
                throw std::invalid_argument("Invalid file count");
            std::vector<desk::Shared> batch;
            try {
                for (gsize i = 0; i < n; ++i) {
                    int index;
                    g_variant_get_child(indices.get(), i, "h", &index);
                    batch.emplace_back(call, index, file_root_, source_, t.writable);
                    desk::check(!batch.back().path.empty() || !docs_.root.empty(), "Outside shared files");
                }
            } catch (const std::exception &e) {
                throw std::invalid_argument(e.what());
            }
            for (auto &file : batch)
                t.files.push_back(std::move(file));
            g_dbus_method_invocation_return_value(call, nullptr);
            return;
        }
        if (method == "RetrieveFiles") {
            std::vector<fs::path> files, staged;
            try {
                for (auto &file : t.files) {
                    if (!file.path.empty()) {
                        file.verify();
                        files.push_back(file.path);
                    } else {
                        auto app = desk::application(desk::identity(bus_, identities_, sender));
                        auto name = fs::read_symlink(desk::descriptor_path(file.fd.n)).filename();
                        auto copy = desk::receive(desk::copies(docs_.work, app), file.fd.n, name);
                        staged.push_back(copy);
                        files.push_back(copy);
                    }
                }
            } catch (const std::exception &e) {
                for (auto &p : staged) {
                    std::error_code ec;
                    fs::remove(p, ec);
                    fs::remove(p.parent_path(), ec);
                }
                fail(call, "NotAllowed", e.what());
                return;
            }
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE_STRING_ARRAY);
            for (auto &p : files)
                g_variant_builder_add(&b, "s", p.c_str());
            g_dbus_method_invocation_return_value(call, g_variant_new("(as)", &b));
            if (!t.autostop)
                return;
        } else
            g_dbus_method_invocation_return_value(call, nullptr);
        emit(t.owner.c_str(), documents_path, transfer, "TransferClosed", g_variant_new("(s)", key));
        transfers_.erase(it);
    }

    static std::string path_bytes(GVariant *value)
    {
        gsize size = 0;
        const auto *raw = static_cast<const char *>(g_variant_get_fixed_array(value, &size, 1));
        while (size && raw[size - 1] == '\0')
            --size;
        return size ? std::string(raw, size) : "";
    }

    static bool basename(std::string_view name)
    {
        return !name.empty() && name != "." && name != ".." && name.find('/') == std::string_view::npos &&
               name.find('\0') == std::string_view::npos;
    }

    bool allowed(const fs::path &path) const
    {
        return desk::within(path, file_root_) || desk::within(path, docs_.root);
    }

    fs::path file_hint(GVariant *options, const char *key) const
    {
        Variant option(g_variant_lookup_value(options, key, G_VARIANT_TYPE_BYTESTRING), g_variant_unref);
        if (!option)
            return {};
        const auto bytes = path_bytes(option.get());
        fs::path hint(bytes);
        if (!hint.is_absolute() || bytes.find('\0') != std::string::npos)
            return {};
        std::error_code error;
        hint = fs::canonical(hint, error);
        return !error && allowed(hint) ? hint : fs::path();
    }

    static void add_choices(GtkFileChooser *dialog, GVariant *options, Request &state)
    {
        Variant choices(g_variant_lookup_value(options, "choices", G_VARIANT_TYPE("a(ssa(ss)s)")),
                        g_variant_unref);
        if (!choices || !g_variant_n_children(choices.get()))
            return;
        auto *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        GVariantIter entries;
        g_variant_iter_init(&entries, choices.get());
        const char *id, *label, *initial;
        GVariant *values;
        while (g_variant_iter_next(&entries, "(&s&s@a(ss)&s)", &id, &label, &values, &initial)) {
            Variant options(values, g_variant_unref);
            GtkWidget *widget = nullptr;
            if (g_variant_n_children(values)) {
                auto *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
                widget = gtk_combo_box_text_new();
                GVariantIter labels;
                g_variant_iter_init(&labels, values);
                const char *value, *text;
                while (g_variant_iter_next(&labels, "(&s&s)", &value, &text))
                    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(widget), value, text);
                if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(widget), initial))
                    gtk_combo_box_set_active(GTK_COMBO_BOX(widget), 0);
                gtk_box_pack_start(GTK_BOX(row), gtk_label_new(label), false, false, 0);
                gtk_box_pack_start(GTK_BOX(row), widget, false, false, 0);
                gtk_box_pack_start(GTK_BOX(box), row, false, false, 0);
            } else {
                widget = gtk_check_button_new_with_label(label);
                gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(widget), std::string_view(initial) == "true");
                gtk_box_pack_start(GTK_BOX(box), widget, false, false, 0);
            }
            state.choices.emplace_back(id, widget);
        }
        gtk_widget_show_all(box);
        gtk_file_chooser_set_extra_widget(dialog, box);
    }

    void choose_file(const char *sender, std::string_view method, GVariant *parameters,
                     GDBusMethodInvocation *call)
    {
        const char *title;
        g_variant_get_child(parameters, 1, "&s", &title);
        Variant options(g_variant_get_child_value(parameters, 2), g_variant_unref);
        const bool save = method == "SaveFile";
        const bool batch = method == "SaveFiles";
        std::vector<std::string> names;
        if (batch) {
            Variant files(g_variant_lookup_value(options.get(), "files", G_VARIANT_TYPE("aay")), g_variant_unref);
            if (files) {
                GVariantIter list;
                g_variant_iter_init(&list, files.get());
                while (auto *item = g_variant_iter_next_value(&list)) {
                    Variant file(item, g_variant_unref);
                    auto name = path_bytes(file.get());
                    if (!basename(name))
                        throw std::invalid_argument("Expected a list of file basenames");
                    names.push_back(std::move(name));
                }
            }
            if (names.empty())
                throw std::invalid_argument("Expected a list of file basenames");
        }
        gboolean modal = true, directory = false, multiple = false;
        g_variant_lookup(options.get(), "modal", "b", &modal);
        g_variant_lookup(options.get(), "directory", "b", &directory);
        g_variant_lookup(options.get(), "multiple", "b", &multiple);
        const auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        try {
            auto &state = requests_.at(path);
            state.batch = std::move(names);
            const auto action =
                save ? GTK_FILE_CHOOSER_ACTION_SAVE
                     : (batch || directory ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN);
            const char *accept = save || batch ? "_Save" : "_Open";
            g_variant_lookup(options.get(), "accept_label", "&s", &accept);
            state.dialog = gtk_file_chooser_dialog_new(title, nullptr, action, "_Cancel", GTK_RESPONSE_CANCEL,
                                                       accept, GTK_RESPONSE_ACCEPT, nullptr);
            auto *dialog = GTK_FILE_CHOOSER(state.dialog);
            gtk_window_set_modal(GTK_WINDOW(state.dialog), modal);
            gtk_dialog_set_default_response(GTK_DIALOG(state.dialog), GTK_RESPONSE_ACCEPT);
            gtk_file_chooser_set_local_only(dialog, true);
            gtk_file_chooser_set_create_folders(dialog, false);
            const auto current_file = save ? file_hint(options.get(), "current_file") : fs::path();
            auto folder = file_hint(options.get(), "current_folder");
            if (folder.empty() || !fs::is_directory(folder))
                folder = !current_file.empty() && fs::is_regular_file(current_file) ? current_file.parent_path()
                                                                                    : file_root_;
            gtk_file_chooser_set_current_folder(dialog, folder.c_str());
            if (save) {
                gtk_file_chooser_set_do_overwrite_confirmation(dialog, true);
                const char *name = "";
                g_variant_lookup(options.get(), "current_name", "&s", &name);
                const auto initial = *name ? std::string(name) : current_file.filename().string();
                if (basename(initial) && g_utf8_validate(initial.c_str(), -1, nullptr))
                    gtk_file_chooser_set_current_name(dialog, initial.c_str());
            } else if (!batch) {
                gtk_file_chooser_set_select_multiple(dialog, multiple);
            }
            Variant current(g_variant_lookup_value(options.get(), "current_filter", G_VARIANT_TYPE("(sa(us))")),
                            g_variant_unref);
            Variant filters(g_variant_lookup_value(options.get(), "filters", G_VARIANT_TYPE("a(sa(us))")),
                            g_variant_unref);
            if (filters && g_variant_n_children(filters.get())) {
                GVariantIter list;
                g_variant_iter_init(&list, filters.get());
                while (auto *entry = g_variant_iter_next_value(&list)) {
                    Variant spec(entry, g_variant_unref);
                    auto *filter = gtk_file_filter_new_from_gvariant(entry);
                    gtk_file_chooser_add_filter(dialog, filter);
                    if (current && g_variant_equal(current.get(), entry))
                        gtk_file_chooser_set_filter(dialog, filter);
                }
            } else if (current) {
                gtk_file_chooser_add_filter(dialog, gtk_file_filter_new_from_gvariant(current.get()));
            }
            add_choices(dialog, options.get(), state);
            const char *parent;
            g_variant_get_child(parameters, 0, "&s", &parent);
            parent_window(state.dialog, parent);
            if (!docs_.root.empty()) {
                gtk_file_chooser_add_shortcut_folder(dialog, docs_.root.c_str(), nullptr);
                if (!directory)
                    document_options(dialog, state);
                if (!save && !batch && !directory) {
                    state.writeback = gtk_check_button_new_with_label("Allow edits to Linux desktop files");
                    gtk_box_pack_end(GTK_BOX(gtk_dialog_get_content_area(GTK_DIALOG(dialog))), state.writeback,
                                     false, false, 4);
                    gtk_widget_show(state.writeback);
                }
            }
            g_object_set_data_full(G_OBJECT(state.dialog), "fpc-request", g_strdup(path.c_str()), g_free);
            g_signal_connect(state.dialog, "response",
                             G_CALLBACK(+[](GtkDialog *dialog, gint code, gpointer data) {
                                 const auto *key =
                                     static_cast<const char *>(g_object_get_data(G_OBJECT(dialog), "fpc-request"));
                                 static_cast<Portal *>(data)->choose_response(key, code);
                             }),
                             this);
            g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
            gtk_window_present(GTK_WINDOW(state.dialog));
        } catch (...) {
            close_request(path);
            throw;
        }
    }

    std::vector<fs::path> selection(GtkFileChooser *dialog, const Request &state) const
    {
        const auto free_names = [](GSList *list) { g_slist_free_full(list, g_free); };
        std::unique_ptr<GSList, decltype(free_names)> names(gtk_file_chooser_get_filenames(dialog), free_names);
        if (!names)
            throw std::runtime_error("No file selected");
        const auto action = gtk_file_chooser_get_action(dialog);
        std::vector<fs::path> result;
        if (action == GTK_FILE_CHOOSER_ACTION_SAVE || !state.batch.empty()) {
            if (names->next)
                throw std::runtime_error("Expected one destination");
            const fs::path selected(static_cast<const char *>(names->data));
            const bool batch = !state.batch.empty();
            const auto parent = fs::canonical(batch ? selected : selected.parent_path());
            if (!fs::is_directory(parent) || !allowed(parent))
                throw std::runtime_error("Invalid save directory");
            if (batch) {
                std::set<fs::path> reserved;
                for (const auto &name : state.batch) {
                    const auto initial = parent / name;
                    auto candidate = initial;
                    for (unsigned suffix = 1;
                         reserved.count(candidate) || fs::exists(fs::symlink_status(candidate)); ++suffix) {
                        candidate = parent / (initial.stem().string() + " (" + std::to_string(suffix) + ")" +
                                              initial.extension().string());
                    }
                    reserved.insert(candidate);
                    result.push_back(std::move(candidate));
                }
            } else {
                const auto target = parent / selected.filename();
                const auto status = fs::symlink_status(target);
                if (!basename(selected.filename().native()) ||
                    (fs::exists(status) && !fs::is_regular_file(status)))
                    throw std::runtime_error("Invalid save destination");
                result.push_back(target);
            }
        } else {
            for (const GSList *item = names.get(); item; item = item->next) {
                const auto file = fs::canonical(static_cast<const char *>(item->data));
                if (!allowed(file) ||
                    (action == GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER ? !fs::is_directory(file)
                                                                     : !fs::is_regular_file(file)))
                    throw std::runtime_error("Invalid selection in the shared file directory");
                result.push_back(file);
            }
        }
        return result;
    }

    void choose_response(const std::string path, int code)
    {
        const auto found = requests_.find(path);
        if (found == requests_.end())
            return;
        const auto sender = found->second.sender;
        guint status = 1;
        GVariant *results = nullptr;
        if (code == GTK_RESPONSE_ACCEPT) {
            status = 2;
            try {
                auto *dialog = GTK_FILE_CHOOSER(found->second.dialog);
                std::vector<CString> uris;
                for (auto file : selection(dialog, found->second)) {
                    if (!desk::within(file, file_root_)) {
                        auto app = desk::application(desk::identity(bus_, identities_, sender.c_str()));
                        const bool saving = gtk_file_chooser_get_action(dialog) == GTK_FILE_CHOOSER_ACTION_SAVE ||
                                            !found->second.batch.empty();
                        auto *edit = found->second.writeback;
                        file = docs_.export_file(
                            app, file, saving || (edit && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(edit))),
                            saving, found->second.remember &&
                                        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(found->second.remember)));
                    }
                    CString uri(g_filename_to_uri(file.c_str(), nullptr, nullptr), g_free);
                    if (!uri)
                        throw std::runtime_error("Invalid file URI");
                    uris.push_back(std::move(uri));
                }
                GVariantBuilder values, paths;
                g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
                g_variant_builder_init(&paths, G_VARIANT_TYPE_STRING_ARRAY);
                for (const auto &uri : uris)
                    g_variant_builder_add(&paths, "s", uri.get());
                g_variant_builder_add(&values, "{sv}", "uris", g_variant_builder_end(&paths));
                if (!found->second.choices.empty()) {
                    GVariantBuilder choices;
                    g_variant_builder_init(&choices, G_VARIANT_TYPE("a(ss)"));
                    for (const auto &[id, widget] : found->second.choices) {
                        const auto *value =
                            GTK_IS_COMBO_BOX(widget)
                                ? gtk_combo_box_get_active_id(GTK_COMBO_BOX(widget))
                                : (gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(widget)) ? "true" : "false");
                        g_variant_builder_add(&choices, "(ss)", id.c_str(), value ? value : "");
                    }
                    g_variant_builder_add(&values, "{sv}", "choices", g_variant_builder_end(&choices));
                }
                if (auto *filter = gtk_file_chooser_get_filter(dialog))
                    g_variant_builder_add(&values, "{sv}", "current_filter", gtk_file_filter_to_gvariant(filter));
                results = g_variant_builder_end(&values);
                status = 0;
            } catch (const std::exception &error) {
                g_printerr("flatpak-compat-portal: %s\n", error.what());
            }
        }
        close_request(path);
        response(path, sender, status, results);
    }

    bool set_saver(bool suspended)
    {
        if (!can_suspend_)
            return false;
        auto *gdk = gdk_display_get_default();
        gdk_x11_display_error_trap_push(gdk);
        XScreenSaverSuspend(display_, suspended);
        return gdk_x11_display_error_trap_pop(gdk) == 0;
    }

    std::optional<bool> saver_active() const
    {
        XScreenSaverInfo info{};
        if (!display_ || !XScreenSaverQueryInfo(display_, DefaultRootWindow(display_), &info))
            return {};
        return info.state == ScreenSaverOn || info.state == ScreenSaverCycle;
    }

    bool owns_session(const std::string &path, const char *sender, GDBusMethodInvocation *call)
    {
        const auto found = sessions_.find(path);
        if (found != sessions_.end() && found->second.sender == sender)
            return true;
        denied(call);
        return false;
    }

    void send_state(const std::string &path, const std::string &owner, std::optional<bool> active)
    {
        GVariantBuilder values;
        g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&values, "{sv}", "session-state", g_variant_new_uint32(1));
        if (active)
            g_variant_builder_add(&values, "{sv}", "screensaver-active", g_variant_new_boolean(*active));
        emit(owner.c_str(), desktop, inhibit, "StateChanged", g_variant_new("(oa{sv})", path.c_str(), &values));
    }

    void close_session(std::string path)
    {
        const auto found = sessions_.find(path);
        if (found == sessions_.end())
            return;
        end_stream(path);
        release_shortcuts(path);
        release_location(path);
        release_capture(path);
        usb_sessions_.erase(path);
        g_dbus_connection_unregister_object(bus_, found->second.registration);
        sessions_.erase(found);
        if (sessions_.empty() && timer_) {
            g_source_remove(timer_);
            timer_ = 0;
        }
    }

    void inhibit_call(const char *sender, std::string_view method, GVariant *parameters,
                      GDBusMethodInvocation *call)
    {
        if (method == "QueryEndResponse") {
            const char *path;
            g_variant_get(parameters, "(&o)", &path);
            if (owns_session(path, sender, call))
                g_dbus_method_invocation_return_value(call, nullptr);
            return;
        }
        const bool add_inhibitor = method == "Inhibit";
        Variant options(g_variant_get_child_value(parameters, add_inhibitor ? 2 : 1), g_variant_unref);
        std::string monitor;
        if (add_inhibitor) {
            guint flags;
            g_variant_get_child(parameters, 1, "u", &flags);
            if (!flags || (flags & ~15U)) {
                fail(call, "InvalidArgument", "Invalid inhibit flags");
                return;
            }
            if (!(flags & 8U) || !can_suspend_) {
                fail(call, "NotSupported", "This session supports only X11 idle inhibition");
                return;
            }
        } else {
            monitor = handle("session", sender, token(options.get(), "session_handle_token"));
            if (sessions_.count(monitor)) {
                fail(call, "Exists", "A monitor already uses this session handle");
                return;
            }
        }
        const auto path = create_request(sender, options.get(), call);
        if (path.empty())
            return;
        if (add_inhibitor) {
            if (!inhibitors_ && !set_saver(true)) {
                close_request(path);
                fail(call, "Failed", "XScreenSaverSuspend failed");
                return;
            }
            ++inhibitors_;
            requests_.at(path).idle_inhibition = true;
            g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
            response(path, sender, 0);
            return;
        }
        guint registration = 0;
        try {
            registration = register_interface(monitor, session);
            sessions_.emplace(monitor, Session{sender, registration});
        } catch (...) {
            if (registration)
                g_dbus_connection_unregister_object(bus_, registration);
            close_request(path);
            throw;
        }
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        GVariantBuilder results;
        g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&results, "{sv}", "session_handle", g_variant_new_string(monitor.c_str()));
        close_request(path);
        response(path, sender, 0, g_variant_builder_end(&results));
        last_active_ = saver_active();
        send_state(monitor, sender, last_active_);
        if (!timer_ && display_) {
            timer_ = g_timeout_add(
                250,
                +[](gpointer data) -> gboolean {
                    auto *self = static_cast<Portal *>(data);
                    const auto active = self->saver_active();
                    if (active != self->last_active_) {
                        self->last_active_ = active;
                        for (const auto &[path, session] : self->sessions_)
                            if (!self->shortcuts_.count(path) && !self->streams_.count(path) &&
                                !self->usb_sessions_.count(path) && !self->locations_.count(path) &&
                                !self->grants_.count(path))
                                self->send_state(path, session.sender, active);
                    }
                    return G_SOURCE_CONTINUE;
                },
                this);
        }
    }

    static void owner_changed(GDBusConnection *, const char *, const char *, const char *, const char *,
                              GVariant *parameters, gpointer data)
    {
        auto *self = static_cast<Portal *>(data);
        const char *name, *old_owner, *new_owner;
        g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
        self->capture_owner_changed(name, old_owner, new_owner);
        if (!*new_owner && std::string_view(name) == old_owner)
            self->release_games(name);
        if (self->notifications_)
            self->notifications_->owner_changed(name, new_owner);
        if (*new_owner || std::string_view(name) != old_owner)
            return;
        self->usb_clients_.erase(name);
        for (auto it = self->streams_.begin(); it != self->streams_.end();) {
            auto stream = (it++)->second;
            if (stream->camera && stream->owner == name)
                self->end_stream(stream->key);
        }
        for (auto it = self->transfers_.begin(); it != self->transfers_.end();) {
            if (it->second.owner == name)
                it = self->transfers_.erase(it);
            else
                ++it;
        }
        for (auto iter = self->requests_.begin(); iter != self->requests_.end();) {
            const auto item = iter++;
            if (item->second.sender == name)
                self->close_request(item->first);
        }
        for (auto iter = self->sessions_.begin(); iter != self->sessions_.end();) {
            const auto item = iter++;
            if (item->second.sender == name)
                self->close_session(item->first);
        }
    }

    GDBusConnection *bus_;
    GNetworkMonitor *monitor_;
    Object<GPowerProfileMonitor> energy_;
    InterfaceInfo info_{nullptr, g_dbus_node_info_unref};
    Object<GSettings> scheme_{nullptr, g_object_unref};
    GtkSettings *gtk_ = nullptr;
    Display *display_ = nullptr;
    bool can_suspend_ = false;
    std::size_t inhibitors_ = 0;
    guint timer_ = 0, owners_ = 0;
    std::optional<bool> last_active_;
    static constexpr std::array<const char *, 3> keys_{"color-scheme", "contrast", "reduced-motion"};
    std::array<guint, 3> values_{};
    std::map<std::string, Request> requests_;
    std::map<std::string, Session> sessions_;
    std::vector<guint> registrations_;
    fs::path file_root_, source_, identities_;
    desk::Documents docs_;
    bool autostart_ = false;
    std::unique_ptr<desk::Notifications> notifications_;
    std::map<std::string, Transfer> transfers_;
};

} // namespace

int main(int argc, char **argv)
{
    Config config;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--help") {
            g_print(
                "flatpak-compat-portal [--file-root DIR] [--file-handoff SOURCE] [--work DIR] [--app-identities "
                "DIR] [--document-root DIR]\n"
                "  [--notifications DIR] [--notification-permissions] [--notification-audio DIR]\n"
                "  [--gtk-print-backend] [--background-autostart] [--remote-clipboard]\n"
                "  [--host-session-bus PATH] [--host-system-bus PATH] [--usb-bridge SOCKET]\n"
                "  [--input-capture-backend org.freedesktop.impl.portal.desktop.NAME]\n"
                "  [--screencast] [--pipewire-root DIR] [--android-camera DIR] [--android-media-status DIR]\n");
            return 0;
        }
        if (arg == "--screencast") {
            config.cast = true;
            continue;
        }
        if (arg == "--remote-clipboard") {
            config.remote = true;
            continue;
        }
        if (arg == "--background-autostart") {
            config.startup = true;
            continue;
        }
        if (arg == "--gtk-print-backend") {
            config.printing = true;
            continue;
        }
        if (arg == "--notification-permissions") {
            config.enforce = true;
            continue;
        }
        if (i + 1 >= argc || !*argv[i + 1])
            return 2;
        if (arg == "--usb-bridge")
            config.usb_bridge = argv[++i];
        else if (arg == "--host-session-bus")
            config.host_session_bus = argv[++i];
        else if (arg == "--host-system-bus")
            config.host_system_bus = argv[++i];
        else if (arg == "--input-capture-backend")
            config.capture_backend = argv[++i];
        else if (arg == "--file-root")
            config.root = argv[++i];
        else if (arg == "--notifications")
            config.notification_ids = argv[++i];
        else if (arg == "--notification-audio")
            config.audio = argv[++i];
        else if (arg == "--pipewire-root")
            config.pipewire = argv[++i];
        else if (arg == "--android-camera")
            config.camera = argv[++i];
        else if (arg == "--android-media-status")
            config.status = argv[++i];
        else if (arg == "--work")
            config.work = argv[++i];
        else if (arg == "--file-handoff")
            config.source = argv[++i];
        else if (arg == "--app-identities")
            config.identities = argv[++i];
        else if (arg == "--document-root")
            config.documents = argv[++i];
        else
            return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    g_setenv("GTK_USE_PORTAL", "0", true);
    if (!gtk_init_check(nullptr, nullptr)) {
        g_printerr("flatpak-compat-portal: a Linux GTK display is required\n");
        return 2;
    }
    try {
        GError *error = nullptr;
        Object<GDBusConnection> connection(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error), g_object_unref);
        if (!connection)
            throw std::runtime_error(Error(error, g_error_free)->message);
        g_dbus_connection_set_exit_on_close(connection.get(), false);
        g_signal_connect(connection.get(), "closed",
                         G_CALLBACK(+[](GDBusConnection *, gboolean, GError *, gpointer) { gtk_main_quit(); }),
                         nullptr);
        Portal service(connection.get(), config);
        Variant name(g_dbus_connection_call_sync(connection.get(), dbus, dbus_path, dbus, "RequestName",
                                                 g_variant_new("(su)", portal, 4U), G_VARIANT_TYPE("(u)"),
                                                 G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &error),
                     g_variant_unref);
        if (!name)
            throw std::runtime_error(Error(error, g_error_free)->message);
        guint result;
        g_variant_get(name.get(), "(u)", &result);
        if (result != 1)
            throw std::runtime_error("the session already has a desktop portal");
        for (const int signal : {SIGTERM, SIGINT}) {
            g_unix_signal_add(
                signal,
                +[](gpointer) -> gboolean {
                    gtk_main_quit();
                    return G_SOURCE_REMOVE;
                },
                nullptr);
        }
        gtk_main();
        g_dbus_connection_flush_sync(connection.get(), nullptr, nullptr);
        return 0;
    } catch (const std::exception &error) {
        g_printerr("flatpak-compat-portal: %s\n", error.what());
        return 2;
    }
}
