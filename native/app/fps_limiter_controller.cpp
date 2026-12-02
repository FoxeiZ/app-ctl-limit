#include "fps_limiter_controller.hpp"
#include "../sys_utils.hpp"
#include "../types.hpp"
#include "fps_overlay_controller.hpp"
#include "resolution_controller.hpp"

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

namespace {

std::atomic<int32_t> s_pending_fps { -1 };
std::atomic<bool> s_overlay_reload_pending { false };
std::atomic<bool> s_resolution_reload_pending { false };
struct sigaction s_old_sa {};

void fps_signal_handler(int sig, siginfo_t *info, void *ucontext) {
    if (info && info->si_code == SI_QUEUE) {
        s_pending_fps.store(info->si_value.sival_int, std::memory_order_release);
        s_overlay_reload_pending.store(true, std::memory_order_release);
        s_resolution_reload_pending.store(true, std::memory_order_release);
        return;
    }

    // sa_sigaction and sa_handler share a union; inspect SA_SIGINFO before dispatching
    if ((s_old_sa.sa_flags & SA_SIGINFO) != 0) {
        if (s_old_sa.sa_sigaction) {
            s_old_sa.sa_sigaction(sig, info, ucontext);
        }
    } else if (s_old_sa.sa_handler && s_old_sa.sa_handler != SIG_DFL && s_old_sa.sa_handler != SIG_IGN) {
        s_old_sa.sa_handler(sig);
    }
}

void sleep_until_ns(uint64_t target_ns) {
    struct timespec sleep_target;
    sleep_target.tv_sec = static_cast<time_t>(target_ns / 1000000000ULL);
    sleep_target.tv_nsec = static_cast<long>(target_ns % 1000000000ULL);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &sleep_target, nullptr) == EINTR) {
        // retry absolute monotonic sleep when interrupted by a signal
    }
}

} // namespace

bool consume_overlay_reload_flag() {
    return s_overlay_reload_pending.exchange(false, std::memory_order_acq_rel);
}

bool has_overlay_reload_flag() {
    return s_overlay_reload_pending.load(std::memory_order_acquire);
}

bool consume_resolution_reload_flag() {
    return s_resolution_reload_pending.exchange(false, std::memory_order_acq_rel);
}

bool has_resolution_reload_flag() {
    return s_resolution_reload_pending.load(std::memory_order_acquire);
}

FpsLimiterController &FpsLimiterController::instance() {
    static FpsLimiterController controller;
    return controller;
}

bool FpsLimiterController::init(const AppConfig &config) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_.store(config.fps_limit.enabled, std::memory_order_release);
    target_fps_.store(config.fps_limit.target_fps, std::memory_order_release);
    live_signal_needed_ = config.fps_limit.enabled || config.overlay.enabled || config.resolution.enabled;

    if (config.fps_limit.target_fps > 0) {
        frame_interval_ns_ = 1000000000ULL / config.fps_limit.target_fps;
    } else {
        frame_interval_ns_ = 16666666ULL;
    }

    last_presentation_ns_ = 0;
    frame_count_ = 0;
    last_log_ns_ = 0;
    fps_window_start_ns_ = 0;
    fps_window_frames_ = 0;
    current_calculated_fps_ = 0.0;
    current_frame_time_ms_ = 0.0;

    if (config.fps_limit.enabled) {
        LOGI("fps limiter initialized with target %u fps (%llu ns interval)",
             config.fps_limit.target_fps, static_cast<unsigned long long>(frame_interval_ns_));
    }
    return true;
}

void FpsLimiterController::post_specialize() {
    if (!live_signal_needed_)
        return;

    // request minimum timer slack for microsecond sleep accuracy
    prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);

    // register real-time signal handler for live fps updates
    int sig = get_fps_signal();
    struct sigaction sa {};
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
    enabled_.store(false, std::memory_order_release);
}

void FpsLimiterController::pace_frame(bool is_fallback_surface) {
    // set minimum timer slack on each render thread (timer slack is per-thread on Linux)
    thread_local bool t_timer_slack_set = false;
    if (!t_timer_slack_set) {
        prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0);
        t_timer_slack_set = true;
    }

    int32_t pending = s_pending_fps.exchange(-1, std::memory_order_acq_rel);
    bool overlay_active = FpsOverlayController::instance().is_enabled();
    bool res_active = ResolutionController::instance().is_enabled();
    bool has_pending = (pending >= 0) || has_overlay_reload_flag() || has_resolution_reload_flag();

    if (!enabled_.load(std::memory_order_acquire) && !has_pending && !overlay_active && !res_active)
        return;

    double report_fps = 0.0;
    double report_ft_ms = 0.0;
    uint32_t effective_target = 0;
    bool run_callbacks = true;
    uint64_t sleep_target_ns = 0;
    uint64_t frame_delta_ns = 0;
    bool account_frame = false;
    bool is_enabled = false;
    uint32_t cur_target = 0;
    uint64_t now_ns = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (pending >= 0) {
            if (pending == 0) {
                enabled_.store(false, std::memory_order_release);
                LOGI("fps limiter disabled on the fly via signal");
            } else {
                uint32_t new_fps = static_cast<uint32_t>(pending);
                enabled_.store(true, std::memory_order_release);
                target_fps_.store(new_fps, std::memory_order_release);
                frame_interval_ns_ = 1000000000ULL / new_fps;
                last_presentation_ns_ = 0;
                frame_count_ = 0;
                last_log_ns_ = 0;
                LOGI("fps limiter updated on the fly via signal: target %u fps (%llu ns interval)",
                     new_fps, static_cast<unsigned long long>(frame_interval_ns_));
            }
        }

        is_enabled = enabled_.load(std::memory_order_acquire);
        cur_target = target_fps_.load(std::memory_order_acquire);
        effective_target = is_enabled ? cur_target : 0;

        now_ns = sys_utils::get_monotonic_ns();
        if (last_presentation_ns_ == 0) {
            last_presentation_ns_ = now_ns;
            last_log_ns_ = now_ns;
            fps_window_start_ns_ = now_ns;
            fps_window_frames_ = 0;
            // still dispatch pending reload callbacks on the first frame
            run_callbacks = has_pending;
        } else {
            frame_delta_ns = (now_ns > last_presentation_ns_) ? (now_ns - last_presentation_ns_) : 0;
            // only apply sub-1ms duplicate drop on fallback Surface hooks, never on EGL/Vulkan presentations
            if (is_fallback_surface && frame_delta_ns < 1000000ULL) {
                run_callbacks = has_pending;
            } else {
                account_frame = true;
                if (is_enabled && frame_interval_ns_ > 0) {
                    uint64_t target_ns = last_presentation_ns_ + frame_interval_ns_;
                    if (now_ns > target_ns + frame_interval_ns_) {
                        last_presentation_ns_ = now_ns;
                    } else if (now_ns < target_ns) {
                        sleep_target_ns = target_ns;
                        last_presentation_ns_ = target_ns;
                    } else {
                        last_presentation_ns_ = target_ns;
                    }
                } else {
                    last_presentation_ns_ = now_ns;
                }

                // merge frame accounting into the first lock whenever no sleep is required
                if (sleep_target_ns == 0) {
                    account_frame_locked(now_ns, frame_delta_ns, is_enabled, cur_target, report_fps, report_ft_ms);
                    account_frame = false;
                }
            }
        }
    }

    // sleep outside mutex_ so other threads are never blocked during frame pacing
    if (sleep_target_ns > 0) {
        sleep_until_ns(sleep_target_ns);
    }

    if (account_frame) {
        std::lock_guard<std::mutex> lock(mutex_);
        account_frame_locked(sys_utils::get_monotonic_ns(), frame_delta_ns, is_enabled, cur_target, report_fps, report_ft_ms);
    }

    if (run_callbacks) {
        FpsOverlayController::instance().on_frame(report_fps, report_ft_ms, effective_target);
        ResolutionController::instance().on_frame();
    }
}

void FpsLimiterController::account_frame_locked(uint64_t current_ns, uint64_t frame_delta_ns,
                                                bool is_enabled, uint32_t cur_target,
                                                double &report_fps, double &report_ft_ms) {
    frame_count_++;
    fps_window_frames_++;

    // update overlay metrics window every 500ms
    uint64_t window_elapsed_ns = (current_ns > fps_window_start_ns_) ? (current_ns - fps_window_start_ns_) : 0;
    if (window_elapsed_ns >= 500000000ULL) {
        double elapsed_sec = static_cast<double>(window_elapsed_ns) / 1e9;
        current_calculated_fps_ = static_cast<double>(fps_window_frames_) / elapsed_sec;
        current_frame_time_ms_ = (current_calculated_fps_ > 0.0) ? (1000.0 / current_calculated_fps_) : 0.0;
        fps_window_frames_ = 0;
        fps_window_start_ns_ = current_ns;
    }

    if (current_calculated_fps_ == 0.0 && frame_delta_ns > 0) {
        report_fps = 1000000000.0 / static_cast<double>(frame_delta_ns);
        report_ft_ms = static_cast<double>(frame_delta_ns) / 1e6;
    } else {
        report_fps = current_calculated_fps_;
        report_ft_ms = current_frame_time_ms_;
    }

    if (current_ns >= last_log_ns_ + 2000000000ULL) {
        if (is_enabled) {
            double elapsed_sec = static_cast<double>(current_ns - last_log_ns_) / 1e9;
            double actual_fps = static_cast<double>(frame_count_) / elapsed_sec;
            LOGD("pacing active: ~%.1f fps (target: %u fps, frames: %llu)",
                 actual_fps, cur_target, static_cast<unsigned long long>(frame_count_));
        }
        frame_count_ = 0;
        last_log_ns_ = current_ns;
    }
}

} // namespace throttler
