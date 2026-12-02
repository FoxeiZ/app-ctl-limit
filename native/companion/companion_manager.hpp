#ifndef ZYGISK_THROTTLER_COMPANION_MANAGER_HPP
#define ZYGISK_THROTTLER_COMPANION_MANAGER_HPP

#include "../config.hpp"
#include "../types.hpp"
#include "cgroup_subsystem.hpp"
#include "cpuset_subsystem.hpp"
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace throttler {

class CompanionManager {
public:
    static CompanionManager &instance();

    bool init();
    void handle_connection(int fd);

private:
    struct TrackedProcess {
        int32_t pid = 0;
        std::string package_name;
        std::chrono::steady_clock::time_point registered_at;
    };

    CompanionManager();
    ~CompanionManager();

    std::vector<std::unique_ptr<IRootSubsystem>> subsystems_;
    std::mutex subsystems_mutex_;
    std::once_flag init_flag_;

    std::mutex reconciler_mutex_;
    std::condition_variable reconciler_cv_;
    std::vector<TrackedProcess> tracked_processes_;
    std::thread reconciler_thread_;
    std::once_flag reconciler_start_flag_;
    bool stop_reconciler_ = false;

    void handle_check_app(int fd, const IpcHeader &hdr);
    void handle_apply_root(int fd, const IpcHeader &hdr);
    void track_process(int32_t pid, const std::string &package_name);
    void reconcile_loop();
};

} // namespace throttler

#endif
