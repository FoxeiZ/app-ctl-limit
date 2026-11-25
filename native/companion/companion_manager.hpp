#ifndef ZYGISK_THROTTLER_COMPANION_MANAGER_HPP
#define ZYGISK_THROTTLER_COMPANION_MANAGER_HPP

#include "../config.hpp"
#include "../types.hpp"
#include "cgroup_subsystem.hpp"
#include "cpuset_subsystem.hpp"
#include <memory>
#include <mutex>
#include <vector>

namespace throttler {

class CompanionManager {
public:
    static CompanionManager &instance();

    bool init();
    void handle_connection(int fd);

private:
    CompanionManager();

    std::vector<std::unique_ptr<IRootSubsystem>> subsystems_;
    std::once_flag init_flag_;

    void handle_check_app(int fd, const IpcHeader &hdr);
    void handle_apply_root(int fd, const IpcHeader &hdr);
};

} // namespace throttler

#endif
