#pragma once

#include "native-rootfs.hh"

#include <array>

namespace fpc {

class ChrootProcess {
public:
    explicit ChrootProcess(Fd connection) : connection_(std::move(connection)) {}
    ChrootProcess(ChrootProcess &&) = default;
    ChrootProcess(const ChrootProcess &) = delete;
    ~ChrootProcess();
    int descriptor() const { return connection_.get(); }
    std::optional<int> status();
private:
    Fd connection_;
    std::optional<int> exit_code_;
};

struct ChrootBackend {
    fs::path endpoint;
    fs::path runtime;
    void check(const fs::path &helper, const fs::path &staging) const;
    ChrootProcess spawn(const RootFS &tree, const std::string &cwd, const std::vector<std::string> &argv,
                        const std::array<int, 3> &streams, int pid_fd, int env_fd, int block_fd,
                        const std::vector<std::pair<int, int>> &forwarded) const;
};

}
