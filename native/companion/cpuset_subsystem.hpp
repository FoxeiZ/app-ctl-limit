#ifndef ZYGISK_THROTTLER_CPUSET_SUBSYSTEM_HPP
#define ZYGISK_THROTTLER_CPUSET_SUBSYSTEM_HPP

#include "../subsystem.hpp"
#include <string>

namespace throttler {

class CpusetSubsystem : public IRootSubsystem {
public:
    explicit CpusetSubsystem(std::string cpuset_root = "/dev/cpuset")
        : root_path_(std::move(cpuset_root))
        , base_path_(root_path_ + "/zygisk_throttler") {}

    const char *name() const override { return "CpusetSubsystem"; }
    bool init() override;
    bool apply_to_process(int pid, const AppConfig &config) override;
    bool unthrottle_process(int pid, const std::string &pkg);

private:
    std::string root_path_;
    std::string base_path_;
    bool available_ = false;

    static bool write_file(const std::string &path, const std::string &content);
    static std::string read_file(const std::string &path);
};

bool is_cpuset_content_attached(const char *cpuset_content, const std::string &pkg);

} // namespace throttler

#endif
