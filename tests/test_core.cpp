#include "app/template_formatter.hpp"
#include "cli/command.hpp"
#include "config.hpp"
#include "types.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using namespace throttler;
using namespace throttler::cli;

namespace {

int g_failures = 0;

void check(bool cond, const char *expr, int line) {
    if (!cond) {
        std::cerr << "FAIL [line " << line << "]: " << expr << "\n";
        ++g_failures;
    }
}

#define EXPECT_TRUE(x) check((x), #x, __LINE__)
#define EXPECT_EQ(a, b) check(((a) == (b)), #a " == " #b, __LINE__)

void test_parse_cores_mask() {
    EXPECT_EQ(parse_cores_mask("0-3"), 0x0FULL);
    EXPECT_EQ(parse_cores_mask("4-7"), 0xF0ULL);
    EXPECT_EQ(parse_cores_mask("0,2,5"), (1ULL << 0) | (1ULL << 2) | (1ULL << 5));
    EXPECT_EQ(parse_cores_mask("0x0F"), 0x0FULL);
    EXPECT_EQ(parse_cores_mask("0XFF"), 0xFFULL);
    EXPECT_EQ(parse_cores_mask(""), 0ULL);
    EXPECT_EQ(parse_cores_mask(nullptr), 0ULL);
    EXPECT_EQ(parse_cores_mask("-1"), 0ULL);
    EXPECT_EQ(parse_cores_mask("3-1"), 0ULL);
    EXPECT_EQ(parse_cores_mask("64-70"), 0ULL);
    EXPECT_EQ(parse_cores_mask("0-"), 0ULL);

    EXPECT_EQ(count_mask_cores(0x0FULL), 4);
    EXPECT_EQ(count_mask_cores(0xFFULL), 8);
    EXPECT_EQ(calculate_quota_us(100000, 50, 4), 200000U);
}

void test_gpu_presets() {
    GpuSpoofConfig cfg {};
    EXPECT_TRUE(get_gpu_preset("adreno-750", cfg));
    EXPECT_EQ(std::string(cfg.vendor), "Qualcomm");
    EXPECT_EQ(std::string(cfg.renderer), "Adreno (TM) 750");

    GpuSpoofConfig bad {};
    EXPECT_TRUE(!get_gpu_preset("nonexistent-gpu", bad));
    EXPECT_EQ(std::string(bad.vendor), "");
}

void test_config_roundtrip_and_edge_cases() {
    namespace fs = std::filesystem;
    fs::path tmp_file = fs::temp_directory_path() / "zygisk_throttler_test_config.json";
    fs::remove(tmp_file);

    auto &mgr = ConfigManager::instance();

    AppConfig app {};
    app.package_name = "com.test.roundtrip";
    app.fps_limit = { true, 45 };
    app.affinity.enabled = true;
    std::strncpy(app.affinity.cores_str, "0-3", sizeof(app.affinity.cores_str) - 1);
    app.affinity.mask = parse_cores_mask("0-3");
    app.cpu_quota = { true, 75, 100000, 300000 };
    app.overlay.enabled = true;
    app.overlay.alignment = OverlayAlignment::BOTTOM_RIGHT;
    app.overlay.offset_x = -12;
    app.overlay.offset_y = 24;
    std::strncpy(app.overlay.custom_template, "%fps%/%target_fps%", sizeof(app.overlay.custom_template) - 1);
    app.resolution = { true, 0.75f, 0, 0, ResolutionMode::VIEWPORT };
    app.texture = { true, 2, 1024, true };

    mgr.set_app_config(app);
    EXPECT_TRUE(mgr.save_to_file(tmp_file.string()));
    EXPECT_TRUE(mgr.load_from_file(tmp_file.string(), true));

    auto loaded = mgr.find_app_config("com.test.roundtrip");
    EXPECT_TRUE(loaded.has_value());
    if (loaded.has_value()) {
        EXPECT_TRUE(loaded->fps_limit.enabled);
        EXPECT_EQ(loaded->fps_limit.target_fps, 45U);
        EXPECT_EQ(loaded->affinity.mask, 0x0FULL);
        EXPECT_EQ(loaded->cpu_quota.quota_us, 300000U);
        EXPECT_EQ(loaded->overlay.alignment, OverlayAlignment::BOTTOM_RIGHT);
        EXPECT_EQ(loaded->overlay.offset_x, -12);
        EXPECT_EQ(loaded->overlay.offset_y, 24);
        EXPECT_EQ(loaded->resolution.mode, ResolutionMode::VIEWPORT);
        EXPECT_EQ(loaded->texture.downscale_factor, 2);
        EXPECT_TRUE(loaded->texture.force_16bit);
    }

    // verify invalid preset falls back to defaults instead of blanking fields
    fs::path preset_file = fs::temp_directory_path() / "zygisk_throttler_test_preset.json";
    {
        std::ofstream ofs(preset_file);
        ofs << R"({
            "version": 1,
            "defaults": {
                "fps_limit": { "enabled": false, "target_fps": 0 },
                "cpu_quota": { "enabled": false, "utilization_percent": 50, "period_us": 0 },
                "gpu_spoof": { "enabled": false, "vendor": "DefaultVendor", "renderer": "DefaultGPU" }
            },
            "apps": {
                "com.test.badpreset": {
                    "gpu_spoof": { "enabled": true, "preset": "does-not-exist" }
                }
            }
        })";
    }

    EXPECT_TRUE(mgr.load_from_file(preset_file.string(), true));
    auto bad_preset_app = mgr.find_app_config("com.test.badpreset");
    EXPECT_TRUE(bad_preset_app.has_value());
    if (bad_preset_app.has_value()) {
        EXPECT_EQ(std::string(bad_preset_app->gpu_spoof.vendor), "DefaultVendor");
        EXPECT_EQ(std::string(bad_preset_app->gpu_spoof.renderer), "DefaultGPU");
        EXPECT_TRUE(bad_preset_app->fps_limit.target_fps >= 1U);
        EXPECT_TRUE(bad_preset_app->cpu_quota.period_us >= 1000U);
    }

    EXPECT_TRUE(mgr.remove_app_config("com.test.badpreset"));
    EXPECT_TRUE(!mgr.find_app_config("com.test.badpreset").has_value());

    fs::remove(tmp_file);
    fs::remove(preset_file);
}

void test_template_formatter() {
    FpsMetrics m { 59.84, 16.72, 60 };
    EXPECT_EQ(TemplateFormatter::format("%fps% FPS (%frame_time% ms) / %target_fps%", m),
              "59.8 FPS (16.7 ms) / 60");
    EXPECT_EQ(TemplateFormatter::format("", m), " ");
    EXPECT_EQ(TemplateFormatter::format("%fps%-%fps%", m), "59.8-59.8");
}

void test_cli_command_parser() {
    std::string captured_pkg;
    std::string captured_offset;
    std::string captured_mode;

    Command root("zctl", "root");
    Command sub("res", "resolution", [&](const ParsedArgs &args) {
        captured_pkg = args.package().value_or(args.positionals().empty() ? "" : args.positionals().front());
        captured_offset = args.get_or("--offset-x", "");
        captured_mode = args.get_or("--mode", "");
        return 0;
    });
    sub.add_option({ "--package", "-p", "pkg", OptionType::REQUIRED, "<pkg>" });
    sub.add_option({ "--offset-x", "", "offset", OptionType::REQUIRED, "<px>" });
    sub.add_option({ "--mode", "", "mode", OptionType::REQUIRED, "<mode>" });
    root.add_subcommand(std::move(sub));

    std::vector<std::string> args_ok = { "zctl", "res", "com.demo", "--offset-x", "-24", "--mode=viewport" };
    std::vector<char *> argv_ok;
    for (auto &s : args_ok) argv_ok.push_back(s.data());

    EXPECT_EQ(root.execute(static_cast<int>(argv_ok.size()), argv_ok.data(), 1), 0);
    EXPECT_EQ(captured_pkg, "com.demo");
    EXPECT_EQ(captured_offset, "-24");
    EXPECT_EQ(captured_mode, "viewport");

    // unknown flag must return non-zero
    std::vector<std::string> args_bad = { "zctl", "res", "com.demo", "--unknown" };
    std::vector<char *> argv_bad;
    for (auto &s : args_bad) argv_bad.push_back(s.data());
    EXPECT_EQ(root.execute(static_cast<int>(argv_bad.size()), argv_bad.data(), 1), 1);

    // duplicate flag must return non-zero
    std::vector<std::string> args_dup = { "zctl", "res", "--mode", "auto", "--mode", "buffer" };
    std::vector<char *> argv_dup;
    for (auto &s : args_dup) argv_dup.push_back(s.data());
    EXPECT_EQ(root.execute(static_cast<int>(argv_dup.size()), argv_dup.data(), 1), 1);
}

void test_ipc_wire_contracts() {
    EXPECT_EQ(IPC_VERSION, 4);
    EXPECT_EQ(sizeof(IpcHeader), 12U);
}

} // namespace

int main() {
    test_parse_cores_mask();
    test_gpu_presets();
    test_config_roundtrip_and_edge_cases();
    test_template_formatter();
    test_cli_command_parser();
    test_ipc_wire_contracts();

    if (g_failures > 0) {
        std::cerr << g_failures << " test check(s) failed\n";
        return 1;
    }
    std::cout << "All core C++ unit tests passed.\n";
    return 0;
}
