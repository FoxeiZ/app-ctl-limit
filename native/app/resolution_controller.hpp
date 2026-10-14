#ifndef ZYGISK_THROTTLER_RESOLUTION_CONTROLLER_HPP
#define ZYGISK_THROTTLER_RESOLUTION_CONTROLLER_HPP

#include "../subsystem.hpp"
#include "../types.hpp"
#include <android/native_window.h>
#include <atomic>
#include <cstdint>
#include <string>

namespace throttler {

class ResolutionController : public IAppSubsystem {
public:
    static ResolutionController &instance();

    const char *name() const override { return "ResolutionController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    const ResolutionConfig &get_config() const { return config_; }
    bool is_enabled() const { return config_.enabled; }
    bool has_pending_reload() const { return reload_needed_.load(std::memory_order_relaxed); }

    void on_native_window_acquired(ANativeWindow *window);
    void filter_surface_query(int32_t attribute, int32_t *value);
    int32_t get_scaled_width(int32_t base_width = 0) const;
    int32_t get_scaled_height(int32_t base_height = 0) const;
    int32_t get_orig_width() const { return orig_w_; }
    int32_t get_orig_height() const { return orig_h_; }
    void record_max_dimensions(int32_t w, int32_t h) {
        if (w > orig_w_)
            orig_w_ = w;
        if (h > orig_h_)
            orig_h_ = h;
    }
    void set_active_dimensions(int32_t w, int32_t h);
    int32_t get_active_width() const { return scaled_w_ > 0 ? scaled_w_ : orig_w_; }
    int32_t get_active_height() const { return scaled_h_ > 0 ? scaled_h_ : orig_h_; }

    void schedule_reload();
    void on_frame();

private:
    ResolutionController() = default;

    ResolutionConfig config_;
    std::string package_name_;
    bool hooks_installed_ = false;

    std::atomic<ANativeWindow *> active_window_ { nullptr };
    std::atomic<bool> reload_needed_ { false };
    int32_t orig_w_ = 0;
    int32_t orig_h_ = 0;
    int32_t format_ = 0;
    int32_t scaled_w_ = 0;
    int32_t scaled_h_ = 0;

    void install_hooks();
    void reload_config_from_file();
    void apply_buffer_geometry(ANativeWindow *window, int32_t w, int32_t h, int32_t format);
};

} // namespace throttler

#endif
