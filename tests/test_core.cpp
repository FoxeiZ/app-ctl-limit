#include "app/resolution_math.hpp"
#include "app/template_formatter.hpp"
#include "app/texture_math.hpp"
#include "cli/command.hpp"
#include "companion/cgroup_subsystem.hpp"
#include "companion/cpuset_subsystem.hpp"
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

void test_texture_math() {
    using namespace throttler::texture_math;

    EXPECT_EQ(aligned_row_bytes(3, 3, 4), 12U);
    EXPECT_EQ(aligned_row_bytes(3, 3, 1), 9U);
    EXPECT_EQ(aligned_row_bytes(5, 2, 4), 12U);

    int32_t tw = 0;
    int32_t th = 0;
    compute_texture_target_dims(256, 128, 0, 2, 0, tw, th);
    EXPECT_EQ(tw, 128);
    EXPECT_EQ(th, 64);

    compute_texture_target_dims(256, 256, 0, 1, 64, tw, th);
    EXPECT_EQ(tw, 64);
    EXPECT_EQ(th, 64);

    // mip level 1 halves the effective max_dimension budget
    compute_texture_target_dims(128, 128, 1, 1, 64, tw, th);
    EXPECT_EQ(tw, 32);
    EXPECT_EQ(th, 32);

    // unsized internalformats stay unsized for GLES 2.0; sized ones map to 16-bit
    EXPECT_EQ(resolve_16bit_internalformat(static_cast<int32_t>(kGlRgba), kGlRgba), static_cast<int32_t>(kGlRgba));
    EXPECT_EQ(resolve_16bit_internalformat(static_cast<int32_t>(kGlRgb), kGlRgb), static_cast<int32_t>(kGlRgb));
    EXPECT_EQ(resolve_16bit_internalformat(0x8058, kGlRgba), kGlRgba4);
    EXPECT_EQ(resolve_16bit_internalformat(0x8051, kGlRgb), kGlRgb565);

    // verify 2x2 -> 1x1 RGBA8888 downsample + RGBA4444 bit packing
    const uint8_t src_rgba[16] = {
        0xF0, 0xA0, 0x50, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    uint8_t ds_rgba[4] = { 0 };
    downsample_pixels(src_rgba, 2, 2, 4, 4, ds_rgba, 1, 1);
    EXPECT_EQ(ds_rgba[0], 0xF0);
    EXPECT_EQ(ds_rgba[1], 0xA0);
    EXPECT_EQ(ds_rgba[2], 0x50);
    EXPECT_EQ(ds_rgba[3], 0x10);

    uint8_t conv16[4] = { 0 };
    uint8_t fused16[4] = { 0 };
    convert_rgba8888_to_rgba4444(ds_rgba, 1, 1, 4, conv16);
    downsample_and_convert_rgba4444(src_rgba, 2, 2, 4, fused16, 1, 1);
    EXPECT_EQ(std::memcmp(conv16, fused16, 2), 0);
    uint16_t packed_rgba4 = 0;
    std::memcpy(&packed_rgba4, fused16, sizeof(packed_rgba4));
    EXPECT_EQ(packed_rgba4, static_cast<uint16_t>(0xFA51));

    // verify RGB888 -> RGB565 bit packing
    const uint8_t src_rgb[4] = { 0xF8, 0xFC, 0xF8, 0x00 };
    uint8_t out_rgb565[4] = { 0 };
    convert_rgb888_to_rgb565(src_rgb, 1, 1, 4, out_rgb565);
    uint16_t packed_rgb565 = 0;
    std::memcpy(&packed_rgb565, out_rgb565, sizeof(packed_rgb565));
    EXPECT_EQ(packed_rgb565, static_cast<uint16_t>(0xFFFF));
}

void test_resolution_math() {
    using namespace throttler::resolution_math;

    EXPECT_TRUE(is_main_surface_dimension(1280, 1280, 640));
    EXPECT_TRUE(is_main_surface_dimension(640, 1280, 640));
    EXPECT_TRUE(!is_main_surface_dimension(64, 1280, 640));

    EXPECT_EQ(compute_scaled_dim(false, 0.5f, 0, 1280, 1280, 640), 1280);
    EXPECT_EQ(compute_scaled_dim(true, 0.5f, 0, 1280, 1280, 640), 640);
    EXPECT_EQ(compute_scaled_dim(true, 0.5f, 0, 64, 1280, 640), 64);
    EXPECT_EQ(compute_scaled_dim(true, 0.5f, 540, 1280, 1280, 640), 540);

    EXPECT_TRUE(should_upscale_viewport(640, 360, 1280, 720));
    EXPECT_TRUE(should_upscale_viewport(1280, 360, 1280, 720));
    EXPECT_TRUE(should_upscale_viewport(640, 720, 1280, 720));
    EXPECT_TRUE(!should_upscale_viewport(1280, 720, 1280, 720));
    EXPECT_TRUE(!should_upscale_viewport(1300, 360, 1280, 720));
    EXPECT_TRUE(!should_upscale_viewport(640, 800, 1280, 720));
    EXPECT_TRUE(!should_upscale_viewport(0, 360, 1280, 720));
}

void test_cgroup_and_cpuset_subsystems() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "zygisk_throttler_sysfs_test";
    std::error_code ec;
    fs::remove_all(root, ec);

    // cgroup v2 path
    const fs::path v2_root = root / "cg_v2";
    const fs::path v1_missing = root / "cg_v1_missing";
    write_text_file(v2_root / "cgroup.controllers", "cpuset cpu io memory\n");

    CgroupSubsystem cg_v2(v2_root.string(), v1_missing.string());
    EXPECT_TRUE(cg_v2.init());
    EXPECT_TRUE(cg_v2.is_v2());

    AppConfig app {};
    app.package_name = "com.test.sysfs";
    app.cpu_quota = { true, 50, 100000, 200000 };
    EXPECT_TRUE(cg_v2.apply_to_process(4242, app));
    EXPECT_EQ(read_text_file(v2_root / "zygisk_throttler" / "com.test.sysfs" / "cpu.max"), "200000 100000");
    EXPECT_EQ(read_text_file(v2_root / "zygisk_throttler" / "com.test.sysfs" / "cgroup.procs"), "4242");

    EXPECT_TRUE(cg_v2.unthrottle_process(4242, "com.test.sysfs"));
    EXPECT_EQ(read_text_file(v2_root / "zygisk_throttler" / "com.test.sysfs" / "cpu.max"), "max 100000");
    EXPECT_EQ(read_text_file(v2_root / "cgroup.procs"), "4242");

    // cgroup v1 fallback without CONFIG_CFS_BANDWIDTH (cpu.shares only)
    const fs::path v2_no_cpu = root / "cg_v2_nocpu";
    const fs::path v1_shares = root / "cg_v1_shares";
    write_text_file(v2_no_cpu / "cgroup.controllers", "cpuset memory\n");
    fs::create_directories(v1_shares, ec);

    CgroupSubsystem cg_v1_fb(v2_no_cpu.string(), v1_shares.string());
    EXPECT_TRUE(cg_v1_fb.init());
    EXPECT_TRUE(!cg_v1_fb.is_v2());
    EXPECT_TRUE(cg_v1_fb.apply_to_process(5150, app));
    EXPECT_EQ(read_text_file(v1_shares / "zygisk_throttler" / "com.test.sysfs" / "cpu.shares"), "512");
    EXPECT_EQ(read_text_file(v1_shares / "zygisk_throttler" / "com.test.sysfs" / "cgroup.procs"), "5150");
    EXPECT_TRUE(cg_v1_fb.unthrottle_process(5150, "com.test.sysfs"));
    EXPECT_EQ(read_text_file(v1_shares / "zygisk_throttler" / "com.test.sysfs" / "cpu.shares"), "1024");
    EXPECT_EQ(read_text_file(v1_shares / "cgroup.procs"), "5150");

    // cgroup v1 with CONFIG_CFS_BANDWIDTH
    const fs::path v1_cfs = root / "cg_v1_cfs";
    const fs::path v1_cfs_app = v1_cfs / "zygisk_throttler" / "com.test.sysfs";
    write_text_file(v1_cfs_app / "cpu.cfs_period_us", "100000");
    write_text_file(v1_cfs_app / "cpu.cfs_quota_us", "-1");

    CgroupSubsystem cg_v1_bw(v2_no_cpu.string(), v1_cfs.string());
    EXPECT_TRUE(cg_v1_bw.init());
    EXPECT_TRUE(!cg_v1_bw.is_v2());
    EXPECT_TRUE(cg_v1_bw.apply_to_process(6160, app));
    EXPECT_EQ(read_text_file(v1_cfs_app / "cpu.cfs_period_us"), "100000");
    EXPECT_EQ(read_text_file(v1_cfs_app / "cpu.cfs_quota_us"), "200000");
    EXPECT_EQ(read_text_file(v1_cfs_app / "cpu.shares"), "512");
    EXPECT_TRUE(cg_v1_bw.unthrottle_process(6160, "com.test.sysfs"));
    EXPECT_EQ(read_text_file(v1_cfs_app / "cpu.cfs_quota_us"), "-1");
    EXPECT_EQ(read_text_file(v1_cfs_app / "cpu.shares"), "1024");

    // cpuset subsystem
    const fs::path cpuset_root = root / "cpuset";
    write_text_file(cpuset_root / "mems", "0\n");
    write_text_file(cpuset_root / "cpus", "0-7\n");

    CpusetSubsystem cpuset(cpuset_root.string());
    EXPECT_TRUE(cpuset.init());
    app.affinity.enabled = true;
    app.affinity.mask = 0x0FULL;
    std::strncpy(app.affinity.cores_str, "0x0F", sizeof(app.affinity.cores_str) - 1);
    EXPECT_TRUE(cpuset.apply_to_process(7170, app));
    EXPECT_EQ(read_text_file(cpuset_root / "zygisk_throttler" / "com.test.sysfs" / "mems"), "0");
    EXPECT_EQ(read_text_file(cpuset_root / "zygisk_throttler" / "com.test.sysfs" / "cpus"), "0-3");
    EXPECT_EQ(read_text_file(cpuset_root / "zygisk_throttler" / "com.test.sysfs" / "cgroup.procs"), "7170");
    EXPECT_TRUE(cpuset.unthrottle_process(7170, "com.test.sysfs"));
    EXPECT_EQ(read_text_file(cpuset_root / "cgroup.procs"), "7170");

    fs::remove_all(root, ec);
}

void test_proc_cgroup_attachment_matching() {
    const std::string pkg = "com.example.game";

    EXPECT_TRUE(is_cpuset_content_attached("/zygisk_throttler/com.example.game\n", pkg));
    EXPECT_TRUE(!is_cpuset_content_attached("/top-app\n", pkg));
    EXPECT_TRUE(!is_cpuset_content_attached("/foreground\n", pkg));
    EXPECT_TRUE(!is_cpuset_content_attached("/zygisk_throttler/com.example.game.pro\n", pkg));
    EXPECT_TRUE(!is_cpuset_content_attached("", pkg));
    EXPECT_TRUE(!is_cpuset_content_attached(nullptr, pkg));

    // cpuset line matching must not satisfy cgroup v1 cpu check when 2:cpu:/top-app drifted
    const char *v1_cpuset_only =
        "4:schedtune:/top-app\n"
        "3:cpuset:/zygisk_throttler/com.example.game\n"
        "2:cpu:/top-app\n"
        "1:blkio:/\n"
        "0::/uid_10444/pid_100\n";
    EXPECT_TRUE(!is_cpu_cgroup_content_attached(v1_cpuset_only, pkg));

    const char *v1_cpu_attached =
        "3:cpuset:/top-app\n"
        "2:cpu:/zygisk_throttler/com.example.game\n"
        "0::/uid_10444/pid_100\n";
    EXPECT_TRUE(is_cpu_cgroup_content_attached(v1_cpu_attached, pkg));

    const char *v1_cpu_combo =
        "2:cpuacct,cpu:/zygisk_throttler/com.example.game\n";
    EXPECT_TRUE(is_cpu_cgroup_content_attached(v1_cpu_combo, pkg));

    const char *v1_cpuacct_only =
        "3:cpuacct:/zygisk_throttler/com.example.game\n"
        "2:cpu:/\n";
    EXPECT_TRUE(!is_cpu_cgroup_content_attached(v1_cpuacct_only, pkg));

    EXPECT_TRUE(is_cpu_cgroup_content_attached("0::/zygisk_throttler/com.example.game\n", pkg));
    EXPECT_TRUE(!is_cpu_cgroup_content_attached("0::/uid_10444/pid_100\n", pkg));
    EXPECT_TRUE(!is_cpu_cgroup_content_attached("2:cpu:/zygisk_throttler/com.example.game2\n", pkg));
    EXPECT_TRUE(!is_cpu_cgroup_content_attached(nullptr, pkg));
}

void test_config_subprocess_fallback() {
    auto &cfg_mgr = ConfigManager::instance();
    const std::string base_pkg = "com.throttler.probe.test_fallback";
    const std::string sub_pkg = base_pkg + ":sub";
    const std::string worker_pkg = base_pkg + ":worker";

    cfg_mgr.remove_app_config(base_pkg);
    cfg_mgr.remove_app_config(sub_pkg);

    AppConfig base_cfg;
    base_cfg.package_name = base_pkg;
    base_cfg.fps_limit.enabled = true;
    base_cfg.fps_limit.target_fps = 30;
    cfg_mgr.set_app_config(base_cfg);

    // subprocess falls back to base package when no explicit :sub entry exists
    auto fallback = cfg_mgr.find_app_config_with_fallback(sub_pkg);
    EXPECT_TRUE(fallback.has_value());
    EXPECT_EQ(fallback->package_name, base_pkg);
    EXPECT_EQ(fallback->fps_limit.target_fps, 30u);

    // explicit :sub entry overrides the base package config
    AppConfig sub_cfg;
    sub_cfg.package_name = sub_pkg;
    sub_cfg.fps_limit.enabled = true;
    sub_cfg.fps_limit.target_fps = 20;
    cfg_mgr.set_app_config(sub_cfg);

    auto exact_sub = cfg_mgr.find_app_config_with_fallback(sub_pkg);
    EXPECT_TRUE(exact_sub.has_value());
    EXPECT_EQ(exact_sub->package_name, sub_pkg);
    EXPECT_EQ(exact_sub->fps_limit.target_fps, 20u);

    // sibling subprocess still uses base fallback
    auto sibling = cfg_mgr.find_app_config_with_fallback(worker_pkg);
    EXPECT_TRUE(sibling.has_value());
    EXPECT_EQ(sibling->package_name, base_pkg);

    // unconfigured package returns nullopt
    EXPECT_TRUE(!cfg_mgr.find_app_config_with_fallback("com.other.unconfigured:sub").has_value());

    cfg_mgr.remove_app_config(base_pkg);
    cfg_mgr.remove_app_config(sub_pkg);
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
    test_texture_math();
    test_resolution_math();
    test_cgroup_and_cpuset_subsystems();
    test_proc_cgroup_attachment_matching();
    test_config_subprocess_fallback();

    if (g_failures > 0) {
        std::cerr << g_failures << " test check(s) failed\n";
        return 1;
    }
    std::cout << "All core C++ unit tests passed.\n";
    return 0;
}
