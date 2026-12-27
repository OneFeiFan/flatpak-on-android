// Optional device test only. This fixture produces a fixed synthetic motion,
// never opens an input device, listens for desktop events or reads keys.
#include <libei.h>
#include <libeis.h>
struct TestSender {
    struct eis *ctx = eis_new(nullptr);
    struct eis_seat *seat = nullptr;
    struct eis_device *device = nullptr;
    bool enabled = false, sent = false;
    void dispatch()
    {
        eis_dispatch(ctx);
        while (auto *ev = eis_get_event(ctx)) {
            if (eis_event_get_type(ev) == EIS_EVENT_CLIENT_CONNECT) {
                auto *client = eis_event_get_client(ev);
                if (seat || eis_client_is_sender(client)) {
                    eis_client_disconnect(client);
                } else {
                    eis_client_connect(client);
                    seat = eis_client_new_seat(client, "portal-test");
                    eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER);
                    eis_seat_add(seat);
                }
            } else if (eis_event_get_type(ev) == EIS_EVENT_SEAT_BIND && !device &&
                       eis_event_seat_has_capability(ev, EIS_DEVICE_CAP_POINTER)) {
                device = eis_seat_new_device(seat);
                eis_device_configure_type(device, EIS_DEVICE_TYPE_VIRTUAL);
                eis_device_configure_name(device, "Test pointer");
                eis_device_configure_capability(device, EIS_DEVICE_CAP_POINTER);
                eis_device_add(device);
                eis_device_resume(device);
            }
            eis_event_unref(ev);
        }
        if (enabled && device && !sent) {
            eis_device_start_emulating(device, 1);
            eis_device_pointer_motion(device, 17, -9);
            eis_device_frame(device, eis_now(ctx));
            eis_device_stop_emulating(device);
            sent = true;
        }
    }
    int connect()
    {
        if (!ctx || eis_setup_backend_fd(ctx))
            return -1;
        g_timeout_add(10, +[](gpointer obj) -> gboolean {
            static_cast<TestSender *>(obj)->dispatch();
            return G_SOURCE_CONTINUE;
        }, this);
        return eis_backend_fd_add_client(ctx);
    }
};
static TestSender &test_sender()
{
    static TestSender sender;
    return sender;
}
static void read_test_motion(int fd)
{
    std::unique_ptr<struct ei, decltype(&ei_unref)> client(ei_new_receiver(nullptr), ei_unref);
    check(client && ei_setup_backend_fd(client.get(), dup(fd)) == 0, "libei setup");
    bool active = false, motion = false;
    auto until = g_get_monotonic_time() + 5000000;
    while (g_get_monotonic_time() < until) {
        ei_dispatch(client.get());
        while (auto *ev = ei_get_event(client.get())) {
            switch (ei_event_get_type(ev)) {
            case EI_EVENT_SEAT_ADDED:
                ei_seat_bind_capabilities(ei_event_get_seat(ev), EI_DEVICE_CAP_POINTER, nullptr);
                break;
            case EI_EVENT_DEVICE_START_EMULATING:
                active = true;
                break;
            case EI_EVENT_POINTER_MOTION:
                motion = active && ei_event_pointer_get_dx(ev) == 17 && ei_event_pointer_get_dy(ev) == -9;
                break;
            case EI_EVENT_FRAME:
                if (motion) {
                    ei_event_unref(ev);
                    g_print("libei_frame=pass dx=17 dy=-9 uid=%d\n", getuid());
                    return;
                }
                break;
            case EI_EVENT_DISCONNECT:
                ei_event_unref(ev);
                throw std::runtime_error("EIS disconnected");
            default:
                break;
            }
            ei_event_unref(ev);
        }
        g_usleep(10000);
    }
    throw std::runtime_error("No EIS pointer frame");
}
