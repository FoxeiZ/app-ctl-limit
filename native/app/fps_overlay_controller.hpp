#ifndef ZYGISK_THROTTLER_FPS_OVERLAY_CONTROLLER_HPP
#define ZYGISK_THROTTLER_FPS_OVERLAY_CONTROLLER_HPP

#include "../subsystem.hpp"
#include <atomic>
#include <jni.h>
#include <mutex>

namespace throttler {

class FpsOverlayController : public IAppSubsystem {
public:
    static FpsOverlayController &instance();

    const char *name() const override { return "FpsOverlayController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    void on_frame(double actual_fps, double frame_time_ms, uint32_t target_fps);
    void schedule_reload() { pending_reload_.store(true, std::memory_order_release); }
    bool has_pending_reload() const { return pending_reload_.load(std::memory_order_acquire); }
    void set_enabled(bool enabled);
    bool is_enabled() const { return enabled_.load(std::memory_order_acquire); }

private:
    FpsOverlayController() = default;

    std::mutex mutex_;
    std::atomic<bool> enabled_ { false };
    std::atomic<uint64_t> next_update_ns_ { 0 };
    OverlayConfig config_;
    std::string package_name_;
    uint64_t last_update_ns_ = 0;
    std::atomic<bool> pending_reload_ { false };

    jclass overlay_class_ = nullptr;
    jmethodID configure_mid_ = nullptr;
    jmethodID update_text_mid_ = nullptr;
    jmethodID hide_mid_ = nullptr;
    jweak last_activity_weak_ = nullptr;
    bool dex_loaded_ = false;
    bool style_dirty_ = true;

    bool load_dex_class_locked(JNIEnv *env);
    void reload_config_if_needed_locked(JNIEnv *env);
    void apply_configuration_locked(JNIEnv *env, jobject activity);
};

} // namespace throttler

#endif
