#ifndef ZYGISK_THROTTLER_FPS_LIMITER_CONTROLLER_HPP
#define ZYGISK_THROTTLER_FPS_LIMITER_CONTROLLER_HPP

#include "../subsystem.hpp"
#include <cstdint>
#include <mutex>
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

    std::mutex mutex_;
    bool enabled_ = false;
    uint32_t target_fps_ = 60;
    uint64_t frame_interval_ns_ = 16666666;
    uint64_t last_presentation_ns_ = 0;
    uint64_t frame_count_ = 0;
    uint64_t last_log_ns_ = 0;
    uint64_t fps_window_start_ns_ = 0;
    uint32_t fps_window_frames_ = 0;
    double current_calculated_fps_ = 0.0;
    double current_frame_time_ms_ = 0.0;
};

} // namespace throttler

#endif
