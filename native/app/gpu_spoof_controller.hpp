#ifndef ZYGISK_THROTTLER_GPU_SPOOF_CONTROLLER_HPP
#define ZYGISK_THROTTLER_GPU_SPOOF_CONTROLLER_HPP

#include "../subsystem.hpp"
#include "../types.hpp"

namespace throttler {

class GpuSpoofController : public IAppSubsystem {
public:
    static GpuSpoofController &instance();

    const char *name() const override { return "GpuSpoofController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    const GpuSpoofConfig &get_config() const { return config_; }

    // returns the unspoofed GL string via original trampoline when glGetString is hooked, or nullptr if unhooked
    static const char *get_real_gl_string(uint32_t name);

private:
    GpuSpoofController() = default;

    GpuSpoofConfig config_;
    bool hooks_installed_ = false;

    void install_hooks();
};

} // namespace throttler

#endif
