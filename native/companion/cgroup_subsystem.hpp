#ifndef ZYGISK_THROTTLER_CGROUP_SUBSYSTEM_HPP
#define ZYGISK_THROTTLER_CGROUP_SUBSYSTEM_HPP

#include "../subsystem.hpp"
#include <string>

namespace throttler {

class CgroupSubsystem : public IRootSubsystem {
public:
    explicit CgroupSubsystem(std::string v2_root = "/sys/fs/cgroup", std::string v1_root = "/dev/cpuctl")
        : v2_root_(std::move(v2_root))
        , v1_root_(std::move(v1_root)) {}

    const char *name() const override { return "CgroupSubsystem"; }
    bool init() override;
    bool apply_to_process(int pid, const AppConfig &config) override;
    bool unthrottle_process(int pid, const std::string &pkg);

    bool is_v2() const { return is_v2_; }

private:
    bool is_v2_ = true;
    std::string v2_root_;
    std::string v1_root_;
    std::string base_path_;

    bool detect_cgroup_version();
    bool setup_v2_hierarchy(const std::string &pkg, uint32_t quota_us, uint32_t period_us);
    bool setup_v1_hierarchy(const std::string &pkg, uint32_t quota_us, uint32_t period_us, uint32_t utilization_percent);
    bool attach_pid(const std::string &pkg, int pid);
    static bool write_file(const std::string &path, const std::string &content);
};

bool is_cpu_cgroup_content_attached(const char *cgroup_content, const std::string &pkg);

} // namespace throttler

#endif
