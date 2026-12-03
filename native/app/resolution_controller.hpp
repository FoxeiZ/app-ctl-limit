#ifndef ZYGISK_THROTTLER_RESOLUTION_CONTROLLER_HPP
#define ZYGISK_THROTTLER_RESOLUTION_CONTROLLER_HPP

#include "../subsystem.hpp"
#include "../types.hpp"
#include <android/native_window.h>
#include <atomic>
#include <cstdint>
#include <jni.h>
#include <mutex>
#include <string>
#include <vector>

namespace throttler {

class ResolutionController : public IAppSubsystem {
public:
    static ResolutionController &instance();

    const char *name() const override { return "ResolutionController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    ResolutionConfig get_config() const;
    bool is_enabled() const { return enabled_.load(std::memory_order_acquire); }
    ResolutionMode get_mode() const { return atomic_mode_.load(std::memory_order_acquire); }

    void on_native_window_acquired(ANativeWindow *window);
    void filter_surface_query(int32_t attribute, int32_t *value);
    int32_t get_scaled_width(int32_t base_width = 0) const;
    int32_t get_scaled_height(int32_t base_height = 0) const;
    void get_scaled_dimensions_fast(int32_t base_w, int32_t base_h, int32_t &out_w, int32_t &out_h) const;
    int32_t get_orig_width() const { return atomic_orig_w_.load(std::memory_order_acquire); }
    int32_t get_orig_height() const { return atomic_orig_h_.load(std::memory_order_acquire); }
    void record_max_dimensions(int32_t w, int32_t h);
    void set_active_dimensions(int32_t w, int32_t h);
    int32_t get_active_width() const {
        int32_t sw = atomic_scaled_w_.load(std::memory_order_acquire);
        return sw > 0 ? sw : atomic_orig_w_.load(std::memory_order_acquire);
    }
    int32_t get_active_height() const {
        int32_t sh = atomic_scaled_h_.load(std::memory_order_acquire);
        return sh > 0 ? sh : atomic_orig_h_.load(std::memory_order_acquire);
    }
    bool is_target_dimension(int32_t w, int32_t h) const;
    bool is_target_dimension_approx(int32_t w, int32_t h, int32_t tolerance = 2) const;
    bool resolve_expanded_dimensions(int32_t w, int32_t h, int32_t &out_orig_w, int32_t &out_orig_h) const;

    void on_frame();
    void on_pre_egl_swap(void *egl_display, void *egl_surface);

private:
    struct SurfaceDimPair {
        int32_t orig_w = 0;
        int32_t orig_h = 0;
        int32_t scaled_w = 0;
        int32_t scaled_h = 0;
    };

    ResolutionController() = default;

    mutable std::mutex mutex_;
    std::atomic<bool> enabled_ { false };
    std::atomic<bool> hooks_installed_ { false };
    std::atomic<ResolutionMode> atomic_mode_ { ResolutionMode::AUTO };
    std::atomic<int32_t> atomic_orig_w_ { 0 };
    std::atomic<int32_t> atomic_orig_h_ { 0 };
    std::atomic<int32_t> atomic_scaled_w_ { 0 };
    std::atomic<int32_t> atomic_scaled_h_ { 0 };
    std::atomic<float> atomic_scale_ { 1.0f };
    std::atomic<int32_t> atomic_fixed_w_ { 0 };
    std::atomic<int32_t> atomic_fixed_h_ { 0 };
    ResolutionConfig config_;
    std::string package_name_;

    struct WindowBaseDims {
        ANativeWindow *window = nullptr;
        int32_t orig_w = 0;
        int32_t orig_h = 0;
    };

    ANativeWindow *active_window_ = nullptr;
    ANativeWindow *last_applied_win_ = nullptr;
    int32_t last_applied_w_ = 0;
    int32_t last_applied_h_ = 0;
    ANativeWindow *last_logged_win_ = nullptr;
    int32_t last_logged_w_ = 0;
    int32_t last_logged_h_ = 0;
    std::atomic<bool> res_dirty_ { false };
    int32_t orig_w_ = 0;
    int32_t orig_h_ = 0;
    int32_t format_ = 0;
    int32_t scaled_w_ = 0;
    int32_t scaled_h_ = 0;
    std::vector<SurfaceDimPair> surface_pairs_;
    std::vector<WindowBaseDims> window_base_dims_;

    jclass hook_class_ = nullptr;
    jmethodID apply_resolution_mid_ = nullptr;
    bool dex_loaded_ = false;

    void sync_atomics_locked();
    void record_surface_pair_locked(int32_t w, int32_t h);
    bool get_window_base_dims_locked(ANativeWindow *window, int32_t &out_w, int32_t &out_h) const;
    void record_window_base_dims_locked(ANativeWindow *window, int32_t w, int32_t h);
    bool resolve_expanded_dimensions_locked(int32_t w, int32_t h, int32_t &out_orig_w, int32_t &out_orig_h) const;
    int32_t compute_scaled_dim_locked(int32_t queried, int32_t orig_dim, int32_t scaled_dim, int32_t fixed_dim) const;
    int32_t get_scaled_width_locked(int32_t base_width) const;
    int32_t get_scaled_height_locked(int32_t base_height) const;
    bool load_dex_class_locked(JNIEnv *env);
    void apply_resolution_to_activity_locked(JNIEnv *env, jobject activity);

    void install_hooks();
    void reload_config_from_file();
    void apply_buffer_geometry(ANativeWindow *window, int32_t w, int32_t h, int32_t format);
};

} // namespace throttler

#endif
