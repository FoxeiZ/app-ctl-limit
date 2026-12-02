#ifndef ZYGISK_THROTTLER_FPS_LIMITER_CONTROLLER_HPP
#define ZYGISK_THROTTLER_FPS_LIMITER_CONTROLLER_HPP

#include "../subsystem.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <time.h>

namespace throttler {

// async-signal-safe reload flags set by the live-update signal handler
bool consume_overlay_reload_flag();
bool has_overlay_reload_flag();
bool consume_resolution_reload_flag();
bool has_resolution_reload_flag();

class FpsLimiterController : public IAppSubsystem {
public:
    static FpsLimiterController &instance();

    const char *name() const override { return "FpsLimiterController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    void pace_frame(bool is_fallback_surface = false);
    bool is_enabled() const { return enabled_.load(std::memory_order_acquire); }
    uint32_t get_target_fps() const { return target_fps_.load(std::memory_order_acquire); }

private:
    FpsLimiterController() = default;

    void account_frame_locked(uint64_t current_ns, uint64_t frame_delta_ns,
                              bool is_enabled, uint32_t cur_target,
                              double &report_fps, double &report_ft_ms);

    std::mutex mutex_;
    std::atomic<bool> enabled_ { false };
    std::atomic<uint32_t> target_fps_ { 60 };
    bool live_signal_needed_ = false;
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
