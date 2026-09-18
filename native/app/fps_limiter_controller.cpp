#include "fps_limiter_controller.hpp"
#include "../types.hpp"

#include <android/log.h>
#include <atomic>
#include <cstring>
#include <errno.h>
#include <signal.h>
#include <sys/prctl.h>

#define TAG "ZygiskThrottlerLimiter"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

static std::atomic<int32_t> s_pending_fps { -1 };
static struct sigaction s_old_sa { };

static void fps_signal_handler(int sig, siginfo_t *info, void *ucontext) {
    if (info && info->si_code == SI_QUEUE) {
        s_pending_fps.store(info->si_value.sival_int, std::memory_order_release);
    } else if (s_old_sa.sa_sigaction) {
        s_old_sa.sa_sigaction(sig, info, ucontext);
    } else if (s_old_sa.sa_handler && s_old_sa.sa_handler != SIG_DFL && s_old_sa.sa_handler != SIG_IGN) {
        s_old_sa.sa_handler(sig);
    }
}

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
    if (!enabled_)
        return;

    // request minimum timer slack for microsecond sleep accuracy
    prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);

    // register real-time signal handler for live fps updates
    int sig = get_fps_signal();
    struct sigaction sa { };
    sa.sa_sigaction = fps_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sig, &sa, &s_old_sa) == 0) {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, sig);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
        LOGI("registered live fps signal handler for signal %d", sig);
    } else {
        LOGE("failed to register live fps signal handler: %s", strerror(errno));
    }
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
    int32_t pending = s_pending_fps.exchange(-1, std::memory_order_acq_rel);
    if (!enabled_ && pending < 0)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    if (pending >= 0) {
        if (pending == 0) {
            enabled_ = false;
            LOGI("fps limiter disabled on the fly via signal");
            return;
        }
        enabled_ = true;
        target_fps_ = static_cast<uint32_t>(pending);
        frame_interval_ns_ = 1000000000ULL / target_fps_;
        last_presentation_ns_ = 0;
        frame_count_ = 0;
        last_log_ns_ = 0;
        LOGI("fps limiter updated on the fly via signal: target %u fps (%llu ns interval)",
             target_fps_, static_cast<unsigned long long>(frame_interval_ns_));
    }

    if (!enabled_ || frame_interval_ns_ == 0)
        return;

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

    // detect genuine hitch or stall (> 1 full frame overdue) and reset baseline
    if (now_ns > target_ns + frame_interval_ns_) {
        last_presentation_ns_ = now_ns;
    } else if (now_ns < target_ns) {
        struct timespec sleep_target;
        sleep_target.tv_sec = static_cast<time_t>(target_ns / 1000000000ULL);
        sleep_target.tv_nsec = static_cast<long>(target_ns % 1000000000ULL);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &sleep_target, nullptr);
        last_presentation_ns_ = target_ns;
    } else {
        // slight jitter: preserve cadence so subsequent frames maintain target fps
        last_presentation_ns_ = target_ns;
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
