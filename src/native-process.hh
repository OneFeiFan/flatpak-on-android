#pragma once
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace launch
{
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using std::string;
using Args = std::vector<string>;
using Env = std::map<string, string>;
using Path = fs::path;
using Clock = std::chrono::steady_clock;
inline volatile sig_atomic_t stopped = 0;
inline void check(bool ok, const string &message)
{
    if (!ok)
        throw std::runtime_error(message);
}
inline string env(const char *name, const string &fallback = {})
{
    auto s = getenv(name);
    return s && *s ? s : fallback;
}
inline string read(const Path &p)
{
    std::ifstream f(p);
    return string(std::istreambuf_iterator<char>(f), {});
}
inline void write(const Path &p, const string &s)
{
    std::ofstream out(p);
    out << s;
    out.close();
    check(out.good(), "write failed: " + p.string());
}
inline void append(Args &a, const Args &b) { a.insert(a.end(), b.begin(), b.end()); }
inline void pause_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline bool executable(const Path &p) { return !access(p.c_str(), X_OK) && fs::is_regular_file(p); }
inline void log(const string &s) { std::cout << s << std::endl; }
struct Process {
    pid_t pid = -1;
    int status = -1;
    string label;
    Process() = default;
    Process(const Process &) = delete;
    Process &operator=(const Process &) = delete;
    ~Process() { stop(); }
    void start(const Args &args, const Env &vars = {}, const Path &output = {}, const Path &error = {},
               int stdout_fd = -1, bool exit_with_parent = true)
    {
        check(!args.empty() && pid < 0, "invalid child process");
        label = fs::path(args.front()).filename();
        status = -1;
        pid_t parent = getpid();
        pid = fork();
        check(pid >= 0, "cannot fork " + label);
        if (pid)
            return;
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        if (setsid() < 0)
            _exit(125);
        if (exit_with_parent)
            prctl(PR_SET_PDEATHSIG, SIGTERM);
        else {
            int input = open("/dev/null", O_RDONLY);
            if (input < 0 || dup2(input, STDIN_FILENO) < 0)
                _exit(125);
            if (input != STDIN_FILENO)
                close(input);
        }
        if (getppid() != parent)
            _exit(125);
        auto redirect = [](int fd, const Path &p) {
            if (p.empty())
                return;
            int stream = open(p.c_str(), O_CREAT | O_APPEND | O_NOFOLLOW | O_WRONLY, 0600);
            if (stream < 0 || dup2(stream, fd) < 0)
                _exit(125);
            if (stream != fd)
                close(stream);
        };
        if (stdout_fd >= 0) {
            if (dup2(stdout_fd, STDOUT_FILENO) < 0)
                _exit(125);
        } else
            redirect(1, output);
        redirect(2, error.empty() ? output : error);
        for (auto &[key, value] : vars)
            setenv(key.c_str(), value.c_str(), 1);
        std::vector<char *> v;
        for (auto &a : args)
            v.push_back(const_cast<char *>(a.c_str()));
        v.push_back(nullptr);
        execvp(v[0], v.data());
        dprintf(2, "exec %s: %s\n", v[0], strerror(errno));
        _exit(127);
    }
    bool running()
    {
        if (pid <= 0)
            return false;
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == 0 || (r < 0 && errno == EINTR))
            return true;
        status = r < 0 ? 125 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        pid = -1;
        return false;
    }
    void stop()
    {
        if (!running())
            return;
        pid_t group = pid;
        if (kill(-group, SIGTERM) < 0)
            kill(group, SIGTERM);
        for (int n = 0; n < 35 && running(); ++n)
            pause_ms(40);
        if (pid > 0) {
            if (kill(-group, SIGKILL) < 0)
                kill(group, SIGKILL);
            while (waitpid(group, nullptr, 0) < 0 && errno == EINTR) {
            }
            pid = -1;
        }
    }
    int wait(int seconds)
    {
        auto end = Clock::now() + std::chrono::seconds(seconds);
        while (running()) {
            if (stopped || (seconds && Clock::now() > end)) {
                stop();
                return stopped ? 128 + stopped : 124;
            }
            pause_ms(30);
        }
        return status;
    }
};
inline int run(const Args &cmd, const Env &env = {}, const Path &out = {}, int seconds = 30, const Path &err = {})
{
    Process p;
    p.start(cmd, env, out, err);
    return p.wait(seconds);
}
inline void require(const Args &cmd, const Env &vars = {}, const Path &out = {}, int seconds = 30)
{
    int rc = run(cmd, vars, out, seconds);
    check(!rc, cmd.at(0) + " failed (" + std::to_string(rc) + ") " + out.string());
}
inline void wait_socket(Process &p, const Path &file, int count = 150)
{
    for (int i = 0; i < count && !stopped; ++i) {
        if (!p.running())
            break;
        if (fs::is_socket(file))
            return;
        pause_ms(60);
    }
    throw std::runtime_error("socket not ready: " + file.string() + " (" + p.label + ")");
}
} // namespace launch
