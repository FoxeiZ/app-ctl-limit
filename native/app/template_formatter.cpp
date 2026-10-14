#include "template_formatter.hpp"
#include <cstdio>
#include <cstring>

namespace throttler {

std::string TemplateFormatter::format(const std::string &tmpl, const FpsMetrics &metrics) {
    if (tmpl.empty())
        return " ";

    char fps_buf[32];
    snprintf(fps_buf, sizeof(fps_buf), "%.1f", metrics.fps);

    char frame_time_buf[32];
    snprintf(frame_time_buf, sizeof(frame_time_buf), "%.1f", metrics.frame_time_ms);

    char target_fps_buf[32];
    snprintf(target_fps_buf, sizeof(target_fps_buf), "%u", metrics.target_fps);

    std::string result = tmpl;

    // replace %fps% placeholder
    size_t pos = 0;
    while ((pos = result.find("%fps%", pos)) != std::string::npos) {
        result.replace(pos, 5, fps_buf);
        pos += strlen(fps_buf);
    }

    // replace %frame_time% placeholder
    pos = 0;
    while ((pos = result.find("%frame_time%", pos)) != std::string::npos) {
        result.replace(pos, 12, frame_time_buf);
        pos += strlen(frame_time_buf);
    }

    // replace %target_fps% placeholder
    pos = 0;
    while ((pos = result.find("%target_fps%", pos)) != std::string::npos) {
        result.replace(pos, 12, target_fps_buf);
        pos += strlen(target_fps_buf);
    }

    return result;
}

} // namespace throttler
