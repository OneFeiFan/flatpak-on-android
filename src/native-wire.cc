#include "native-wire.hh"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <arpa/inet.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fpc {

[[noreturn]] void system_error(const char *operation)
{
    throw std::system_error(errno, std::generic_category(), operation);
}

Fd::Fd(Fd &&other) noexcept : fd_(other.release()) {}
Fd &Fd::operator=(Fd &&other) noexcept
{
    if (this != &other) {
        reset();
        fd_ = other.release();
    }
    return *this;
}
Fd::~Fd() { reset(); }
int Fd::release() noexcept { return std::exchange(fd_, -1); }
void Fd::reset() noexcept { if (*this) close(release()); }

Fd checked_fd(int fd, const char *operation)
{
    if (fd < 0)
        system_error(operation);
    return Fd(fd);
}

void write_all(int fd, std::string_view data)
{
    while (!data.empty()) {
        const auto count = write(fd, data.data(), data.size());
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            system_error("write");
        if (!count)
            throw std::runtime_error("short write");
        data.remove_prefix(static_cast<std::size_t>(count));
    }
}

std::string read_payload(int fd, std::size_t limit)
{
    struct stat status {};
    if (fstat(fd, &status) < 0)
        system_error("fstat");
    if (!S_ISREG(status.st_mode))
        throw std::runtime_error("FD_INVALID: payload must be a regular file or memfd");
    std::string data;
    std::array<char, 8192> buffer {};
    while (data.size() <= limit) {
        const auto count = read(fd, buffer.data(), std::min(buffer.size(), limit - data.size() + 1));
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            system_error("read payload");
        if (!count)
            return data;
        data.append(buffer.data(), static_cast<std::size_t>(count));
    }
    throw std::runtime_error("FD_INVALID: payload exceeds size limit");
}

bool one_of(std::string_view value, std::initializer_list<std::string_view> options)
{
    return std::find(options.begin(), options.end(), value) != options.end();
}

static Json own(json_object *value)
{
    if (!value)
        throw std::bad_alloc();
    return Json(value, &json_object_put);
}

Json object() { return own(json_object_new_object()); }
Json array() { return own(json_object_new_array()); }
Json number(int value) { return own(json_object_new_int(value)); }
Json boolean(bool value) { return own(json_object_new_boolean(value)); }
Json null() { return Json(nullptr, &json_object_put); }
Json string(std::string_view value)
{
    return own(json_object_new_string_len(value.empty() ? "" : value.data(), static_cast<int>(value.size())));
}
void set(json_object *object, const char *key, Json value)
{
    if (json_object_object_add(object, key, value.get()) < 0)
        throw std::bad_alloc();
    value.release();
}
void append(json_object *array, Json value)
{
    if (json_object_array_add(array, value.get()) < 0)
        throw std::bad_alloc();
    value.release();
}
json_object *get(json_object *object, const char *key)
{
    json_object *result = nullptr;
    json_object_object_get_ex(object, key, &result);
    return result;
}
std::string_view bytes(json_object *value)
{
    if (!json_object_is_type(value, json_type_string))
        throw std::runtime_error("SPEC_INVALID: expected a string");
    return {json_object_get_string(value), static_cast<std::size_t>(json_object_get_string_len(value))};
}

// Encode otherwise-invalid UTF-8 bytes exactly as Python's filesystem
// surrogate escape does. This keeps paths and environment values lossless.
std::string encode_json(json_object *value)
{
    std::string_view raw(json_object_to_json_string_ext(value, JSON_C_TO_STRING_NOSLASHESCAPE));
    std::string result;
    result.reserve(raw.size());
    constexpr char digits[] = "0123456789abcdef";
    while (!raw.empty()) {
        const auto byte = static_cast<unsigned char>(raw.front());
        std::size_t size = 0;
        if (byte < 0x80) size = 1;
        if (byte >= 0xc2 && byte <= 0xdf) size = 2;
        if (byte >= 0xe0 && byte <= 0xef) size = 3;
        if (byte >= 0xf0 && byte <= 0xf4) size = 4;
        const auto second = raw.size() > 1 ? static_cast<unsigned char>(raw[1]) : 0;
        const bool bounded = (byte != 0xe0 || second >= 0xa0) && (byte != 0xed || second < 0xa0) &&
                             (byte != 0xf0 || second >= 0x90) && (byte != 0xf4 || second < 0x90);
        if (size && size <= raw.size() && bounded &&
            std::all_of(raw.begin() + 1, raw.begin() + size,
                        [](unsigned char part) { return (part & 0xc0) == 0x80; })) {
            result.append(raw.substr(0, size));
            raw.remove_prefix(size);
        } else {
            result += "\\udc";
            result.push_back(digits[byte >> 4]);
            result.push_back(digits[byte & 15]);
            raw.remove_prefix(1);
        }
    }
    return result;
}

static unsigned hex(std::string_view digits)
{
    unsigned value = 0;
    for (const auto digit : digits) {
        value *= 16;
        if (digit >= '0' && digit <= '9') value += digit - '0';
        else if (digit >= 'a' && digit <= 'f') value += digit - 'a' + 10;
        else if (digit >= 'A' && digit <= 'F') value += digit - 'A' + 10;
        else return 0;
    }
    return value;
}

static std::string restore_filesystem_bytes(std::string_view raw)
{
    std::string restored;
    restored.reserve(raw.size());
    bool quoted = false;
    while (!raw.empty()) {
        if (quoted && raw.front() == '\\' && raw.size() >= 2) {
            if (raw[1] == 'u' && raw.size() >= 6) {
                const unsigned code = hex(raw.substr(2, 4));
                if (raw.substr(2, 4) == "0000")
                    throw std::runtime_error("SPEC_INVALID: embedded NUL in protocol string");
                if (code >= 0xdc80 && code <= 0xdcff) {
                    restored.push_back(static_cast<char>(code & 0xff));
                    raw.remove_prefix(6);
                    continue;
                }
                std::size_t size = 6;
                if (code >= 0xd800 && code <= 0xdbff && raw.size() >= 12 && raw.substr(6, 2) == "\\u") {
                    const unsigned low = hex(raw.substr(8, 4));
                    if (low >= 0xdc00 && low <= 0xdfff)
                        size = 12;
                }
                restored.append(raw.substr(0, size));
                raw.remove_prefix(size);
                continue;
            }
            restored.append(raw.substr(0, 2));
            raw.remove_prefix(2);
            continue;
        }
        if (raw.front() == '"')
            quoted = !quoted;
        restored.push_back(raw.front());
        raw.remove_prefix(1);
    }
    return restored;
}

sockaddr_un unix_address(const std::filesystem::path &path)
{
    const auto name = path.string();
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (name.empty() || name.size() >= sizeof(address.sun_path) || name.find('\0') != std::string::npos)
        throw std::runtime_error("invalid AF_UNIX socket path");
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    return address;
}

Fd unix_socket() { return checked_fd(socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0), "socket"); }
Fd connect_unix(const std::filesystem::path &path)
{
    const auto address = unix_address(path);
    auto socket = unix_socket();
    if (connect(socket.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
        system_error("connect");
    return socket;
}

ucred peer_credentials(int fd)
{
    ucred peer {};
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) < 0)
        system_error("getsockopt SO_PEERCRED");
    if (size != sizeof(peer))
        throw std::runtime_error("invalid peer credentials");
    return peer;
}

void send_packet(int fd, std::string_view data, const std::vector<int> &fds)
{
    iovec part {const_cast<char *>(data.data()), data.size()};
    // Linux accepts at most SCM_MAX_FD (253) descriptors at once.
    alignas(cmsghdr) std::array<unsigned char, CMSG_SPACE(253 * sizeof(int))> control {};
    if (fds.size() > 253)
        throw std::runtime_error("too many socket descriptors");
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    if (!fds.empty()) {
        const auto bytes = fds.size() * sizeof(int);
        message.msg_control = control.data();
        message.msg_controllen = CMSG_SPACE(bytes);
        auto *attachment = CMSG_FIRSTHDR(&message);
        attachment->cmsg_level = SOL_SOCKET;
        attachment->cmsg_type = SCM_RIGHTS;
        attachment->cmsg_len = CMSG_LEN(bytes);
        std::memcpy(CMSG_DATA(attachment), fds.data(), bytes);
    }
    ssize_t sent;
    do {
        sent = sendmsg(fd, &message, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent < 0)
        system_error("sendmsg");
    if (static_cast<std::size_t>(sent) != data.size())
        throw std::runtime_error("short protocol write");
}

static constexpr std::size_t header_size = 14;

static std::array<char, header_size> header(std::size_t length, std::size_t count)
{
    std::array<char, header_size> buffer {'F', 'P', 'C', 'K'};
    const auto version = htons(protocol_version);
    const auto size = htonl(static_cast<std::uint32_t>(length));
    const auto fds = htonl(static_cast<std::uint32_t>(count));
    std::memcpy(buffer.data() + 4, &version, sizeof(version));
    std::memcpy(buffer.data() + 6, &size, sizeof(size));
    std::memcpy(buffer.data() + 10, &fds, sizeof(fds));
    return buffer;
}

Frame receive_frame(int fd)
{
    std::vector<char> packet(header_size + max_frame);
    std::vector<Fd> fds;
    fds.reserve(max_fds);
    alignas(cmsghdr) std::array<unsigned char, CMSG_SPACE(max_fds * sizeof(int))> control {};
    iovec part {packet.data(), packet.size()};
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    ssize_t received;
    do {
        received = recvmsg(fd, &message, MSG_CMSG_CLOEXEC);
    } while (received < 0 && errno == EINTR);
    if (received < 0)
        system_error("recvmsg");
    if (!received)
        throw std::runtime_error("peer disconnected");
    for (auto *data = CMSG_FIRSTHDR(&message); data; data = CMSG_NXTHDR(&message, data)) {
        if (data->cmsg_level != SOL_SOCKET || data->cmsg_type != SCM_RIGHTS)
            continue;
        const auto size = data->cmsg_len - CMSG_LEN(0);
        for (std::size_t offset = 0; offset + sizeof(int) <= size; offset += sizeof(int)) {
            int received_fd;
            std::memcpy(&received_fd, CMSG_DATA(data) + offset, sizeof(received_fd));
            fds.emplace_back(received_fd);
        }
    }
    if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || fds.size() > max_fds ||
        static_cast<std::size_t>(received) < header_size)
        throw std::runtime_error("SPEC_INVALID: truncated protocol frame");
    const auto length = static_cast<std::size_t>(received) - header_size;
    const auto expected = header(length, fds.size());
    if (!std::equal(expected.begin(), expected.end(), packet.begin()))
        throw std::runtime_error("SPEC_INVALID: malformed protocol header");

    auto decoded = restore_filesystem_bytes({packet.data() + header_size, length});
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> parser(json_tokener_new(), &json_tokener_free);
    if (!parser)
        throw std::bad_alloc();
    json_tokener_set_flags(parser.get(), JSON_TOKENER_STRICT);
    Json value(json_tokener_parse_ex(parser.get(), decoded.data(), static_cast<int>(decoded.size())),
               &json_object_put);
    if (json_tokener_get_error(parser.get()) != json_tokener_success ||
        !json_object_is_type(value.get(), json_type_object))
        throw std::runtime_error("SPEC_INVALID: expected a JSON object");
    return {std::move(value), std::move(fds)};
}

void send_frame(int fd, json_object *request, const std::vector<int> &fds)
{
    const auto data = encode_json(request);
    if (data.size() > max_frame || fds.size() > max_fds)
        throw std::runtime_error("SPEC_INVALID: frame exceeds protocol limits");
    const auto prefix = header(data.size(), fds.size());
    std::string packet(prefix.data(), prefix.size());
    packet += data;
    send_packet(fd, packet, fds);
}

}
