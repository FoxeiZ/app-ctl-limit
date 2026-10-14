#ifndef ZYGISK_THROTTLER_TEXTURE_CONTROLLER_HPP
#define ZYGISK_THROTTLER_TEXTURE_CONTROLLER_HPP

#include "../subsystem.hpp"
#include "../types.hpp"

namespace throttler {

class TextureController : public IAppSubsystem {
public:
    static TextureController &instance();

    const char *name() const override { return "TextureController"; }
    bool init(const AppConfig &config) override;
    void post_specialize() override;
    void shutdown() override;

    const TextureConfig &get_config() const { return config_; }

private:
    TextureController() = default;

    TextureConfig config_;
    bool hooks_installed_ = false;

    void install_hooks();
};

} // namespace throttler

#endif
