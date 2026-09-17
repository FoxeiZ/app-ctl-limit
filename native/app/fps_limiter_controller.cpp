#include "fps_limiter_controller.hpp"

#include <sys/prctl.h>
#include <android/log.h>

#define TAG "ZygiskThrottlerLimiter"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace throttler {

FpsLimiterController &FpsLimiterController::instance() {
    static FpsLimiterController controller;
    return controller;
}

bool FpsLimiterController::init(const AppConfig &config) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = config.fps_limit.enabled;
    target_fps_ = config.fps_limit.target_fps;

    if (target_fps_ > 0) {
        frame_interval_ns_ = 1000000000ULL / target_fps_;
    } else {
        frame_interval_ns_ = 16666666ULL;
    }

    last_presentation_ns_ = 0;
    frame_count_ = 0;
    last_log_ns_ = 0;
    if (enabled_) {
        LOGI("fps limiter initialized with target %u fps (%llu ns interval)",
             target_fps_, static_cast<unsigned long long>(frame_interval_ns_));
    }
    return true;
}

void FpsLimiterController::post_specialize() {
    if (!enabled_) return;

    // request minimum timer slack for microsecond sleep accuracy
    prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
}

void FpsLimiterController::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = false;
}

static inline uint64_t get_monotonic_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;
}

void FpsLimiterController::pace_frame() {
    if (!enabled_ || frame_interval_ns_ == 0) return;

    std::lock_guard<std::mutex> lock(mutex_);

    uint64_t now_ns = get_monotonic_ns();
    if (last_presentation_ns_ == 0) {
        last_presentation_ns_ = now_ns;
        last_log_ns_ = now_ns;
        LOGI("pace_frame: initial baseline established (interval=%llu ns, %u fps)",
             static_cast<unsigned long long>(frame_interval_ns_), target_fps_);
        return;
    }

    // drop duplicate or nested presentation calls within the same frame window
    uint64_t dedup_threshold_ns = std::min<uint64_t>(3000000ULL, frame_interval_ns_ / 4);
    if (now_ns >= last_presentation_ns_ && (now_ns - last_presentation_ns_) < dedup_threshold_ns) {
        return;
    }

    uint64_t target_ns = last_presentation_ns_ + frame_interval_ns_;

    if (now_ns < target_ns) {
        struct timespec sleep_target;
        sleep_target.tv_sec = static_cast<time_t>(target_ns / 1000000000ULL);
        sleep_target.tv_nsec = static_cast<long>(target_ns % 1000000000ULL);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &sleep_target, nullptr);
        last_presentation_ns_ = target_ns;
    } else {
        // frame took longer than interval; reset baseline to current presentation time
        last_presentation_ns_ = now_ns;
    }

    frame_count_++;
    uint64_t current_ns = get_monotonic_ns();
    if (current_ns >= last_log_ns_ + 2000000000ULL) {
        double elapsed_sec = static_cast<double>(current_ns - last_log_ns_) / 1e9;
        double actual_fps = static_cast<double>(frame_count_) / elapsed_sec;
        LOGI("pacing active: ~%.1f fps (target: %u fps, frames: %llu)",
             actual_fps, target_fps_, static_cast<unsigned long long>(frame_count_));
        frame_count_ = 0;
        last_log_ns_ = current_ns;
    }
}

} // namespace throttler
