#pragma once

#include <json-c/json.h>

#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <sys/socket.h>
#include <sys/un.h>

namespace fpc {

inline constexpr int protocol_version = 1;
inline constexpr std::size_t max_frame = 128 * 1024;
inline constexpr std::size_t max_fds = 64;
inline constexpr std::size_t max_payload = 32 * 1024 * 1024;

[[noreturn]] void system_error(const char *operation);

class Fd {
public:
    explicit Fd(int fd = -1) noexcept : fd_(fd) {}
    Fd(Fd &&other) noexcept;
    Fd &operator=(Fd &&other) noexcept;
    Fd(const Fd &) = delete;
    ~Fd();
    explicit operator bool() const { return fd_ >= 0; }
    int get() const { return fd_; }
    int release() noexcept;
    void reset() noexcept;
private:
    int fd_;
};

Fd checked_fd(int fd, const char *operation);
void write_all(int fd, std::string_view data);
std::string read_payload(int fd, std::size_t limit);
bool one_of(std::string_view value, std::initializer_list<std::string_view> options);

using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
Json object();
Json array();
Json number(int value);
Json boolean(bool value);
Json null();
Json string(std::string_view value);
void set(json_object *object, const char *key, Json value);
void append(json_object *array, Json value);
json_object *get(json_object *object, const char *key);
std::string_view bytes(json_object *value);
std::string encode_json(json_object *value);

sockaddr_un unix_address(const std::filesystem::path &path);
Fd unix_socket();
Fd connect_unix(const std::filesystem::path &path);
ucred peer_credentials(int fd);
void send_packet(int fd, std::string_view data, const std::vector<int> &fds = {});

struct Frame {
    Json request;
    std::vector<Fd> fds;
};
Frame receive_frame(int fd);
void send_frame(int fd, json_object *request, const std::vector<int> &fds = {});

}
