#pragma once
#include "native-process.hh"
namespace launch
{
struct Audio {
    Process server, stream, player, events;
    int event_fd = -1;
    string partial;
    Clock::time_point rescan{};
    ~Audio() { stop(); }
    void subscribe()
    {
        int fd[2];
        if (pipe2(fd, O_CLOEXEC))
            return;
        if (fcntl(fd[0], F_SETFL, O_NONBLOCK) < 0) {
            close(fd[0]);
            close(fd[1]);
            return;
        }
        try {
            auto vars_copy = vars;
            vars_copy["LC_ALL"] = "C";
            events.start({root / "bin/pactl", "subscribe"}, vars_copy, {}, logfile, fd[1]);
        } catch (...) {
            close(fd[0]);
            close(fd[1]);
            throw;
        }
        close(fd[1]);
        event_fd = fd[0];
    }
    bool changed(Clock::time_point now)
    {
        bool active = stream.running();
        bool refresh = now >= rescan;
        bool listening = events.running();
        if (listening) {
            char buf[2048];
            for (int n = 0; n < 8; n++) {
                ssize_t size = ::read(event_fd, buf, sizeof buf);
                if (size <= 0)
                    break;
                partial.append(buf, size);
                auto last = partial.rfind('\n');
                if (last != string::npos) {
                    if (partial.find("source-output") < last)
                        refresh = true;
                    partial.erase(0, last + 1);
                }
                if (partial.size() > 4096)
                    partial.clear();
            }
        }
        // A periodic reconciliation covers a missed event or an older pactl.
        if (refresh)
            rescan = now + (active || !listening ? 500ms : 3500ms);
        return refresh;
    }
    Env vars;
    Path root, dir, work, logfile, playing;
    string source;
    Clock::time_point poll{}, deadline{}, retry{};
    string guest;
    int pactl(Args args, string *out = nullptr)
    {
        args.insert(args.begin(), root / "bin/pactl");
        Path output = out ? dir / "reply" : logfile;
        if (out)
            write(output, "");
        int rc = run(args, vars, output, 4, logfile);
        if (out)
            *out = read(output);
        return rc;
    }
    bool output(const string &preload)
    {
        Env server_env = vars;
        if (!preload.empty())
            server_env["LD_PRELOAD"] = preload;
        server.start(
            {root / "bin/pulseaudio", "-n", "--daemonize=no", "--exit-idle-time=-1", "--use-pid-file=no",
             "--disable-shm=yes", "--log-level=notice",
             "--dl-search-path=" + (root / "lib/pulseaudio/modules").string(),
             "--load=module-native-protocol-unix socket=" + (dir / "native").string() + " auth-cookie-enabled=no"},
            server_env, logfile);
        try {
            wait_socket(server, dir / "native", 70);
        } catch (const std::exception &) {
            return false;
        }
        for (string backend : {"module-aaudio-sink", "module-sles-sink"}) {
            if (!pactl({"load-module", backend, "sink_name=flatpak_output"}) &&
                !pactl({"set-default-sink", "flatpak_output"})) {
                log("android_audio_backend=" + backend);
                return true;
            }
        }
        return false;
    }
    void start(const Path &base, const Path &logs, const Path &prefix, const Path &fallback, bool mic)
    {
        root = executable(prefix / "bin/pulseaudio") ? prefix : fallback;
        check(executable(root / "bin/pulseaudio") && executable(root / "bin/pactl"),
              "Install the host PulseAudio package");
        work = base;
        dir = base / "run/pulse";
        logfile = logs / "audio.log";
        write(logfile, "");
        fs::create_directories(dir / "state");
        fs::create_directories(work / "run/notification-audio");
        write(dir / "client.conf", "autospawn = no\n");
        vars = {{"LD_LIBRARY_PATH",
                 root.string() + "/lib:" + root.string() + "/lib/pulseaudio:" + prefix.string() + "/lib"},
                {"PULSE_RUNTIME_PATH", dir},
                {"PULSE_STATE_PATH", dir / "state"},
                {"PULSE_CLIENTCONFIG", dir / "client.conf"},
                {"PULSE_SERVER", "unix:" + (dir / "native").string()}};
        if (!output("")) {
            server.stop();
            string lib = sizeof(void *) == 8 ? "/system/lib64/liblzma.so" : "/system/lib/liblzma.so";
            check(read(logfile).find("Xzs_Construct") != string::npos && fs::exists(lib),
                  "No working Android audio sink");
            fs::remove(dir / "native");
            check(output(lib), "PulseAudio liblzma retry failed");
        }
        guest = "unix:/work/run/pulse/native";
        if (mic) {
            string response;
            if (!pactl({"load-module", "module-pipe-source", "source_name=flatpak_microphone",
                        "file=" + (dir / "microphone.pcm").string(), "rate=48000", "channels=1",
                        "format=s16le"}) &&
                !pactl({"set-default-source", "flatpak_microphone"}) &&
                !pactl({"list", "short", "sources"}, &response)) {
                std::istringstream lines(response);
                string line;
                while (std::getline(lines, line)) {
                    string id, name;
                    std::istringstream(line) >> id >> name;
                    if (name == "flatpak_microphone")
                        source = id;
                }
            }
            if (!source.empty())
                subscribe();
            log("microphone_source=" + (source.empty() ? string("unavailable") : source));
        }
    }
    void service()
    {
        if (guest.empty())
            return;
        check(server.running(), "PulseAudio exited");
        auto now = Clock::now();
        if (now < poll)
            return;
        poll = now + 350ms;
        if (!source.empty() && changed(now)) {
            string data;
            bool active = false;
            if (!pactl({"list", "short", "source-outputs"}, &data)) {
                std::istringstream lines(data);
                string line;
                while (std::getline(lines, line)) {
                    string id, selected;
                    std::istringstream(line) >> id >> selected;
                    if (selected == source)
                        active = true;
                }
            }
            if (active && !stream.running() && now >= retry) {
                stream.start({work / "broker/flatpak-compat-host", "media", work / "run/android-media",
                              "microphone", dir / "microphone.pcm"},
                             {}, logfile);
                log("microphone_capture=started");
                retry = now + 2s;
                rescan = now + 500ms;
            } else if (!active && stream.running()) {
                stream.stop();
                retry = Clock::time_point{};
                log("microphone_capture=stopped");
            }
        }
        if (!playing.empty()) {
            if (player.running() && now < deadline)
                return;
            player.stop();
            log(player.status == 0 ? "notification_audio=played" : "notification_audio=failed");
            fs::remove(playing);
            playing.clear();
        }
        for (const auto &file : fs::directory_iterator(work / "run/notification-audio")) {
            if (file.path().extension() != ".ready" || file.is_symlink() || !file.is_regular_file())
                continue;
            playing = file.path();
            deadline = now + 8s;
            player.start({root / "bin/paplay", "--stream-name=FlatpakNotification", playing}, vars, logfile);
            break;
        }
    }
    void stop()
    {
        stream.stop();
        player.stop();
        events.stop();
        if (event_fd >= 0) {
            close(event_fd);
            event_fd = -1;
        }
        server.stop();
    }
};
} // namespace launch
