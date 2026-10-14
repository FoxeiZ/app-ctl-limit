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
    bool has_pending_reload() const { return pending_reload_.load(std::memory_order_relaxed) || res_dirty_.load(std::memory_order_relaxed); }
    void set_enabled(bool enabled);
    bool is_enabled() const { return enabled_; }
    void set_jvm(JavaVM *jvm) { jvm_ = jvm; }
    void sync_resolution(bool enabled, float scale, int32_t fixed_w, int32_t fixed_h);

private:
    FpsOverlayController() = default;

    std::mutex mutex_;
    bool enabled_ = false;
    OverlayConfig config_;
    ResolutionConfig res_config_;
    std::atomic<bool> res_dirty_ { false };
    std::string package_name_;
    uint64_t last_update_ns_ = 0;
    std::atomic<bool> pending_reload_ { false };

    JavaVM *jvm_ = nullptr;
    jclass overlay_class_ = nullptr;
    jmethodID configure_mid_ = nullptr;
    jmethodID update_text_mid_ = nullptr;
    jmethodID hide_mid_ = nullptr;
    jmethodID apply_resolution_mid_ = nullptr;
    bool dex_loaded_ = false;

    JNIEnv *get_jni_env();
    bool load_dex_class(JNIEnv *env);
    jobject get_foreground_activity(JNIEnv *env);
    void reload_config_if_needed(JNIEnv *env);
    void apply_configuration(JNIEnv *env, jobject activity);
    void apply_resolution(JNIEnv *env, jobject activity);
};

} // namespace throttler

#endif
