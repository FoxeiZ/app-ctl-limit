#ifndef ZYGISK_THROTTLER_TEMPLATE_FORMATTER_HPP
#define ZYGISK_THROTTLER_TEMPLATE_FORMATTER_HPP

#include <string>
#include <cstdint>

namespace throttler {

struct FpsMetrics {
    double fps = 0.0;
    double frame_time_ms = 0.0;
    uint32_t target_fps = 60;
};

class TemplateFormatter {
public:
    static std::string format(const std::string &tmpl, const FpsMetrics &metrics);
};

} // namespace throttler

#endif
