#include "template_formatter.hpp"
#include <cstdio>
#include <cstring>

namespace throttler {

std::string TemplateFormatter::format(const std::string &tmpl, const FpsMetrics &metrics) {
    if (tmpl.empty())
        return " ";

    char fps_buf[32];
    int fps_len = snprintf(fps_buf, sizeof(fps_buf), "%.1f", metrics.fps);

    char frame_time_buf[32];
    int ft_len = snprintf(frame_time_buf, sizeof(frame_time_buf), "%.1f", metrics.frame_time_ms);

    char target_fps_buf[32];
    int target_len = snprintf(target_fps_buf, sizeof(target_fps_buf), "%u", metrics.target_fps);

    std::string result;
    result.reserve(tmpl.size() + 32);

    size_t pos = 0;
    const size_t n = tmpl.size();
    while (pos < n) {
        size_t pct = tmpl.find('%', pos);
        if (pct == std::string::npos) {
            result.append(tmpl, pos, n - pos);
            break;
        }
        if (pct > pos) {
            result.append(tmpl, pos, pct - pos);
        }

        if (tmpl.compare(pct, 5, "%fps%") == 0) {
            if (fps_len > 0)
                result.append(fps_buf, static_cast<size_t>(fps_len));
            pos = pct + 5;
        } else if (tmpl.compare(pct, 12, "%frame_time%") == 0) {
            if (ft_len > 0)
                result.append(frame_time_buf, static_cast<size_t>(ft_len));
            pos = pct + 12;
        } else if (tmpl.compare(pct, 12, "%target_fps%") == 0) {
            if (target_len > 0)
                result.append(target_fps_buf, static_cast<size_t>(target_len));
            pos = pct + 12;
        } else {
            result.push_back('%');
            pos = pct + 1;
        }
    }

    return result;
}

} // namespace throttler
