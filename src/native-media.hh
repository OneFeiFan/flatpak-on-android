#pragma once
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace companion
{
class Connection
{
    struct Socket {
        int n = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        ~Socket()
        {
            if (n >= 0)
                close(n);
        }
    } fd;
    static void check(bool ok, const char *message)
    {
        if (!ok)
            throw std::runtime_error(message);
    }

  public:
    int first = 0, second = 0, power = 0;
    Connection(const Connection &) = delete;
    void read_all(char *p, size_t n) const
    {
        while (n) {
            auto size = read(fd.n, p, n);
            if (size < 0 && errno == EINTR)
                continue;
            check(size > 0, "Media companion disconnected");
            p += size;
            n -= size;
        }
    }
    Connection(const std::filesystem::path &pairing, const std::string &method)
    {
        std::string line;
        std::ifstream(pairing) >> line;
        auto colon = line.find(':');
        check(colon > 0 && colon <= 5 && line.size() == colon + 33 &&
                  line.substr(0, colon).find_first_not_of("0123456789") == std::string::npos &&
                  line.substr(colon + 1).find_first_not_of("0123456789abcdef") == std::string::npos,
              "Invalid pairing");
        int port = std::stoi(line);
        check(port > 0 && port <= 65535, "Invalid port");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        timeval tv{12, 0};
        check(fd.n >= 0 && !setsockopt(fd.n, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)),
              "Media socket unavailable");
        tv.tv_sec = 5;
        check(!setsockopt(fd.n, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)), "Media timeout unavailable");
        check(!connect(fd.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), "Companion not reachable");
        std::string cmd = line.substr(colon + 1) + " " + method + "\n";
        for (size_t i = 0; i < cmd.size();) {
            auto n = send(fd.n, cmd.data() + i, cmd.size() - i, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR)
                continue;
            check(n > 0, "Media request write failed");
            i += n;
        }
        std::string header, status, extra;
        while (header.size() < 96) {
            char c;
            read_all(&c, 1);
            if (c == '\n')
                break;
            header += c;
        }
        std::istringstream fields(header);
        check((fields >> status >> first >> second) && status == "OK" && header.size() < 96,
              "Media request failed");
        if (method == "status")
            check((fields >> power) && !(unsigned(first | second | power) & ~1U), "Bad media status");
        check(!(fields >> extra), "Malformed media response");
    }
};
} // namespace companion
