#ifndef ZYGISK_THROTTLER_FPS_LIMITER_CONTROLLER_HPP
#define ZYGISK_THROTTLER_FPS_LIMITER_CONTROLLER_HPP

#include "../subsystem.hpp"
#include <cstdint>
#include <time.h>

namespace throttler {

class FpsLimiterController : public IAppSubsystem {
public:
    static FpsLimiterController &instance();

    const char *name() const override { return "FpsLimiterController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    void pace_frame();
    bool is_enabled() const { return enabled_; }
    uint32_t get_target_fps() const { return target_fps_; }

private:
    FpsLimiterController() = default;

    bool enabled_ = false;
    uint32_t target_fps_ = 60;
    uint64_t frame_interval_ns_ = 16666666;
    uint64_t last_target_ns_ = 0;
};

} // namespace throttler

#endif
