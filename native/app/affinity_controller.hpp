#ifndef ZYGISK_THROTTLER_AFFINITY_CONTROLLER_HPP
#define ZYGISK_THROTTLER_AFFINITY_CONTROLLER_HPP

#include "../subsystem.hpp"
#include <sched.h>

namespace throttler {

class AffinityController : public IAppSubsystem {
public:
    const char *name() const override { return "AffinityController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

private:
    bool enabled_ = false;
    uint64_t mask_ = 0;
    cpu_set_t cpu_set_;

    void setup_cpu_set();
};

} // namespace throttler

#endif
