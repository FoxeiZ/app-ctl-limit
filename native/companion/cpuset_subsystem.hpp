#ifndef ZYGISK_THROTTLER_CPUSET_SUBSYSTEM_HPP
#define ZYGISK_THROTTLER_CPUSET_SUBSYSTEM_HPP

#include "../subsystem.hpp"
#include <string>

namespace throttler {

class CpusetSubsystem : public IRootSubsystem {
public:
    const char *name() const override { return "CpusetSubsystem"; }
    bool init() override;
    bool apply_to_process(int pid, const AppConfig &config) override;
    bool unthrottle_process(int pid, const std::string &pkg);

private:
    std::string base_path_ = "/dev/cpuset/zygisk_throttler";
    bool available_ = false;

    static bool write_file(const std::string &path, const std::string &content);
    static std::string read_file(const std::string &path);
};

} // namespace throttler

#endif
