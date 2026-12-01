#include "app/template_formatter.hpp"
#include "cli/command.hpp"
#include "companion/helper_staging.hpp"
#include "config.hpp"
#include "types.hpp"

#include <chrono>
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

    EXPECT_EQ(count_mask_cores(0ULL), 0);
    EXPECT_EQ(count_mask_cores(0x0FULL), 4);
    EXPECT_EQ(count_mask_cores(0xFFULL), 8);
    EXPECT_EQ(format_cores_list(0ULL), "");
    EXPECT_EQ(format_cores_list(0x0FULL), "0-3");
    EXPECT_EQ(format_cores_list(0xF0ULL), "4-7");
    EXPECT_EQ(format_cores_list(0x15ULL), "0,2,4");
    EXPECT_EQ(format_cores_list(0xF3ULL), "0-1,4-7");
    EXPECT_EQ(calculate_quota_us(100000, 50, 4), 200000U);
}

void test_gpu_presets() {
    GpuSpoofConfig cfg {};
    std::strncpy(cfg.extensions, "GL_STALE_EXT", sizeof(cfg.extensions) - 1);
    EXPECT_TRUE(get_gpu_preset("adreno-750", cfg));
    EXPECT_EQ(std::string(cfg.vendor), "Qualcomm");
    EXPECT_EQ(std::string(cfg.renderer), "Adreno (TM) 750");
    EXPECT_EQ(std::string(cfg.extensions), "");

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
                },
                "com.test.preset_disabled": {
                    "gpu_spoof": { "preset": "adreno-750" }
                },
                "com.test.malformed": {
                    "fps_limit": { "enabled": true, "target_fps": "not-a-number" },
                    "resolution": { "enabled": true, "scale": -2.5, "fixed_width": -100, "fixed_height": -200 },
                    "texture": { "enabled": true, "downscale_factor": -4, "max_dimension": -512 }
                }
            }
        })";
    }

    // loading a distinct path without force=true must not false-hit on previous file stamp
    EXPECT_TRUE(mgr.load_from_file(preset_file.string(), false));
    auto bad_preset_app = mgr.find_app_config("com.test.badpreset");
    EXPECT_TRUE(bad_preset_app.has_value());
    if (bad_preset_app.has_value()) {
        EXPECT_EQ(std::string(bad_preset_app->gpu_spoof.vendor), "DefaultVendor");
        EXPECT_EQ(std::string(bad_preset_app->gpu_spoof.renderer), "DefaultGPU");
        EXPECT_TRUE(bad_preset_app->fps_limit.target_fps >= 1U);
        EXPECT_TRUE(bad_preset_app->cpu_quota.period_us >= 1000U);
    }

    auto preset_disabled = mgr.find_app_config("com.test.preset_disabled");
    EXPECT_TRUE(preset_disabled.has_value());
    if (preset_disabled.has_value()) {
        EXPECT_TRUE(!preset_disabled->gpu_spoof.enabled);
        EXPECT_EQ(std::string(preset_disabled->gpu_spoof.renderer), "Adreno (TM) 750");
    }

    auto malformed = mgr.find_app_config("com.test.malformed");
    EXPECT_TRUE(malformed.has_value());
    if (malformed.has_value()) {
        EXPECT_TRUE(malformed->fps_limit.target_fps >= 1U);
        EXPECT_TRUE(malformed->resolution.scale >= 0.05f && malformed->resolution.scale <= 1.0f);
        EXPECT_EQ(malformed->resolution.fixed_width, 0);
        EXPECT_EQ(malformed->resolution.fixed_height, 0);
        EXPECT_EQ(malformed->texture.downscale_factor, 1);
        EXPECT_EQ(malformed->texture.max_dimension, 0U);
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
    EXPECT_EQ(TemplateFormatter::format("%%fps% %unknown% 100%", m), "%59.8 %unknown% 100%");
    EXPECT_EQ(TemplateFormatter::format("%fps%%frame_time%%target_fps%", m), "59.816.760");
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

    // OPTIONAL flag before positional package name must NOT swallow the package
    std::string opt_pkg;
    std::string opt_enable;
    std::string opt_tmpl;
    Command opt_root("zctl", "root");
    Command opt_sub("cpu", "cpu", [&](const ParsedArgs &args) {
        opt_pkg = args.package().value_or(args.positionals().empty() ? "" : args.positionals().front());
        opt_enable = args.get_or("--enable", "");
        opt_tmpl = args.get_or("--template", "");
        return 0;
    });
    opt_sub.add_option({ "--package", "-p", "pkg", OptionType::REQUIRED, "<pkg>" });
    opt_sub.add_option({ "--enable", "", "enable", OptionType::OPTIONAL, "[cores]" });
    opt_sub.add_option({ "--template", "", "tmpl", OptionType::REQUIRED, "<str>" });
    opt_root.add_subcommand(std::move(opt_sub));

    std::vector<std::string> args_opt_pkg = { "zctl", "cpu", "--enable", "com.example.game" };
    std::vector<char *> argv_opt_pkg;
    for (auto &s : args_opt_pkg) argv_opt_pkg.push_back(s.data());
    EXPECT_EQ(opt_root.execute(static_cast<int>(argv_opt_pkg.size()), argv_opt_pkg.data(), 1), 0);
    EXPECT_EQ(opt_pkg, "com.example.game");
    EXPECT_EQ(opt_enable, "true");

    // OPTIONAL flag with explicit non-package value works for global defaults
    opt_pkg.clear();
    opt_enable.clear();
    std::vector<std::string> args_opt_val = { "zctl", "cpu", "--enable", "0-3" };
    std::vector<char *> argv_opt_val;
    for (auto &s : args_opt_val) argv_opt_val.push_back(s.data());
    EXPECT_EQ(opt_root.execute(static_cast<int>(argv_opt_val.size()), argv_opt_val.data(), 1), 0);
    EXPECT_EQ(opt_pkg, "");
    EXPECT_EQ(opt_enable, "0-3");

    // REQUIRED flag accepts values starting with '-' when not a known option
    opt_pkg.clear();
    opt_tmpl.clear();
    std::vector<std::string> args_dash = { "zctl", "cpu", "com.example.game", "--template", "- %fps% FPS" };
    std::vector<char *> argv_dash;
    for (auto &s : args_dash) argv_dash.push_back(s.data());
    EXPECT_EQ(opt_root.execute(static_cast<int>(argv_dash.size()), argv_dash.data(), 1), 0);
    EXPECT_EQ(opt_pkg, "com.example.game");
    EXPECT_EQ(opt_tmpl, "- %fps% FPS");
}

void test_ipc_wire_contracts() {
    EXPECT_EQ(IPC_VERSION, 6);
    EXPECT_EQ(sizeof(IpcHeader), 12U);
    EXPECT_EQ(sizeof(IpcCheckAppReq), 136U);
}

std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_text_file(const std::filesystem::path &path, const std::string &content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void test_temp_root_helper_staging() {
    EXPECT_EQ(base_package_name("com.example.game:remote"), "com.example.game");
    EXPECT_EQ(base_package_name("com.example.game"), "com.example.game");
    EXPECT_EQ(base_package_name(""), "");
    EXPECT_EQ(base_package_name(nullptr), "");

    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "zygisk_throttler_staging_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    const fs::path modules_dir = root / "modules";
    const fs::path other_helper = modules_dir / "aaa_other_mod" / "system" / "lib64" / "libshadowhook_nothing.so";
    const fs::path other_helper32 = modules_dir / "aaa_other_mod" / "system" / "lib" / "libshadowhook_nothing.so";
    const fs::path throttler_mod = modules_dir / "zygisk_throttler";
    const fs::path throttler_helper = throttler_mod / "helper" / "lib64" / "libshadowhook_nothing.so";

    write_text_file(other_helper, "other-64");
    write_text_file(other_helper32, "other-32");
    write_text_file(throttler_helper, "v1-payload");

    char found[512];
    EXPECT_TRUE(find_shadowhook_helper(modules_dir.string().c_str(), true, found, sizeof(found)));
    EXPECT_TRUE(fs::path(found) == throttler_helper);

    // skip disabled or pending-removal modules
    write_text_file(throttler_mod / "disable", "");
    EXPECT_TRUE(find_shadowhook_helper(modules_dir.string().c_str(), true, found, sizeof(found)));
    EXPECT_TRUE(fs::path(found) == other_helper);
    fs::remove(throttler_mod / "disable", ec);

    write_text_file(throttler_mod / "remove", "");
    EXPECT_TRUE(find_shadowhook_helper(modules_dir.string().c_str(), true, found, sizeof(found)));
    EXPECT_TRUE(fs::path(found) == other_helper);
    fs::remove(throttler_mod / "remove", ec);

    write_text_file(modules_dir / "aaa_other_mod" / "disable", "");
    EXPECT_TRUE(find_shadowhook_helper(modules_dir.string().c_str(), true, found, sizeof(found)));
    EXPECT_TRUE(fs::path(found) == throttler_helper);

    // stage into missing code_cache dir
    const fs::path user_root = root / "user";
    const fs::path legacy_root = root / "data";
    const fs::path pkg_dir = user_root / "0" / "com.example.game";
    const fs::path staged_dst = pkg_dir / "code_cache" / "libshadowhook_nothing.so";
    fs::create_directories(pkg_dir, ec);

    EXPECT_TRUE(ensure_shadowhook_helper_with_roots(modules_dir.string().c_str(),
                                                    user_root.string().c_str(),
                                                    legacy_root.string().c_str(),
                                                    "com.example.game:render",
                                                    10123,
                                                    true));
    EXPECT_TRUE(fs::exists(staged_dst));
    EXPECT_EQ(read_text_file(staged_dst), "v1-payload");
    EXPECT_TRUE(!helper_needs_refresh(throttler_helper.string().c_str(), staged_dst.string().c_str()));

    // upgrade with size change refreshes stale copy
    write_text_file(throttler_helper, "v2-updated-payload");
    EXPECT_TRUE(helper_needs_refresh(throttler_helper.string().c_str(), staged_dst.string().c_str()));
    EXPECT_TRUE(ensure_shadowhook_helper_with_roots(modules_dir.string().c_str(),
                                                    user_root.string().c_str(),
                                                    legacy_root.string().c_str(),
                                                    "com.example.game",
                                                    10123,
                                                    true));
    EXPECT_EQ(read_text_file(staged_dst), "v2-updated-payload");

    // same-size upgrade with newer timestamp still refreshes
    write_text_file(throttler_helper, "v3-updated-payload");
    const auto bumped_time = fs::last_write_time(throttler_helper) + std::chrono::seconds(5);
    fs::last_write_time(throttler_helper, bumped_time);
    EXPECT_TRUE(helper_needs_refresh(throttler_helper.string().c_str(), staged_dst.string().c_str()));
    EXPECT_TRUE(ensure_shadowhook_helper_with_roots(modules_dir.string().c_str(),
                                                    user_root.string().c_str(),
                                                    legacy_root.string().c_str(),
                                                    "com.example.game",
                                                    10123,
                                                    true));
    EXPECT_EQ(read_text_file(staged_dst), "v3-updated-payload");

    // lookup prefers user path over legacy path
    const fs::path legacy_dst = legacy_root / "com.example.game" / "code_cache" / "libshadowhook_nothing.so";
    write_text_file(legacy_dst, "legacy-copy");
    EXPECT_EQ(select_shadowhook_helper_path(staged_dst.string().c_str(),
                                            legacy_dst.string().c_str()),
              staged_dst.string());
    fs::remove(staged_dst, ec);
    EXPECT_EQ(select_shadowhook_helper_path(staged_dst.string().c_str(),
                                            legacy_dst.string().c_str()),
              legacy_dst.string());

    fs::remove_all(root, ec);
}

} // namespace

int main() {
    test_parse_cores_mask();
    test_gpu_presets();
    test_config_roundtrip_and_edge_cases();
    test_template_formatter();
    test_cli_command_parser();
    test_ipc_wire_contracts();
    test_temp_root_helper_staging();

    if (g_failures > 0) {
        std::cerr << g_failures << " test check(s) failed\n";
        return 1;
    }
    std::cout << "All core C++ unit tests passed.\n";
    return 0;
}
