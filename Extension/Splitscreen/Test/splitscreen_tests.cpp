#include "Engine/Core/Platform/game_instance.h"
#include "Engine/Core/Platform/splitscreen_paths.h"
#include "Extension/Splitscreen/splitscreen_model.h"
#include "Extension/Splitscreen/splitscreen_pacer_model.h"
#include "Extension/Splitscreen/splitscreen_perf_model.h"
#include "Extension/Splitscreen/splitscreen_press_latch.h"
#include "Extension/Splitscreen/splitscreen_scaling_model.h"
#include <Windows.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace dingosdk::splitscreen;
namespace paths = dingosdk::splitscreen_paths;
namespace gi = dingosdk::game_instance;

void expect(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void test_allowlists() {
    expect(is_valid_graphics_preset("Low") && is_valid_graphics_preset("Medium") &&
           is_valid_graphics_preset("High") && is_valid_graphics_preset("Ultra") &&
           is_valid_graphics_preset("Custom"), "valid presets accepted");
    expect(!is_valid_graphics_preset("Low; -evil") && !is_valid_graphics_preset("low") &&
           !is_valid_graphics_preset(""), "malformed presets rejected");
    expect(canonical_graphics_preset("BadPreset") == "Low", "invalid preset canonicalizes to Low");
    expect(canonical_layout("vert") == "vertical" && canonical_layout("bogus") == "horizontal", "layout canonicalization");
    expect(parse_layout_strict("multi_monitor") == Layout::multi_monitor && !parse_layout_strict("vert"), "strict layout parse");
    expect(canonical_audio_mode("mute") == "mute_guest" && canonical_audio_mode("bad") == "full_both", "audio canonicalization");
    expect(parse_audio_mode_strict("spatial_pan") == AudioMode::spatial_pan && !parse_audio_mode_strict("pan"), "strict audio parse");
}

void test_viewports_and_monitors() {
    const auto v1 = compute_viewports(1, 1920, 1080, Layout::horizontal);
    expect(v1.size() == 1 && v1[0] == ViewportRect{0, 0, 1920, 1080}, "1P fullscreen");
    const auto v2h = compute_viewports(2, 1920, 1080, Layout::horizontal);
    expect(v2h.size() == 2 && v2h[0] == ViewportRect{0, 0, 1920, 540} && v2h[1] == ViewportRect{0, 540, 1920, 540}, "2P horizontal");
    const auto v2v = compute_viewports(2, 1920, 1080, Layout::vertical);
    expect(v2v.size() == 2 && v2v[0] == ViewportRect{0, 0, 960, 1080} && v2v[1] == ViewportRect{960, 0, 960, 1080}, "2P vertical");
    const auto v3 = compute_viewports(3, 1920, 1080, Layout::horizontal);
    expect(v3.size() == 3 && v3[0].width == 1920 && v3[1].width == 960 && v3[2].x == 960, "3P T-split");
    const auto v4 = compute_viewports(4, 1920, 1080, Layout::horizontal);
    expect(v4.size() == 4 && v4[3] == ViewportRect{960, 540, 960, 540}, "4P quadrant");

    const std::vector<ScreenRect> mons{{0, 0, 1920, 1080}, {1920, 0, 3840, 1080}};
    const auto mm = compute_assigned_viewports(mons, {true, true, false, false}, {0, 1, 0, 0}, Layout::multi_monitor);
    expect(mm.size() == 2 && mm[0].monitor_idx == 0 && mm[1].monitor_idx == 1 && mm[1].global_rect.left == 1920, "multi-monitor layout");
    expect(resolve_monitor_index_for_slot(Layout::multi_monitor, 2, {0, 1, 0, 0}, 1) == 1, "resolve monitor for slot");
}

void test_audio_matrix() {
    const auto full = compute_channel_volumes(AudioMode::full_both, 1, {true, true, false, false});
    expect(full == ChannelVolumes{1.0f, 1.0f}, "full_both stereo");
    const auto muted = compute_channel_volumes(AudioMode::mute_guest, 1, {true, true, false, false});
    expect(muted == ChannelVolumes{0.0f, 0.0f}, "mute_guest silences guest");
    const auto p1 = compute_channel_volumes(AudioMode::spatial_pan, 0, {true, true, false, false});
    const auto p2 = compute_channel_volumes(AudioMode::spatial_pan, 1, {true, true, false, false});
    expect(p1 == ChannelVolumes{1.0f, 0.0f} && p2 == ChannelVolumes{0.0f, 1.0f}, "2P spatial pan");
    const auto p2_inv = compute_channel_volumes(AudioMode::spatial_pan, 1, {true, true, false, false}, Layout::horizontal, true);
    expect(p2_inv == ChannelVolumes{1.0f, 0.0f}, "inverted spatial pan");
    float l[2]{1.0f, 0.0f}, r[2]{0.0f, 1.0f};
    downmix_stereo_to_mono(l, r, 2);
    expect(std::fabs(l[0] - 0.5f) < 0.001f && std::fabs(r[1] - 0.5f) < 0.001f, "mono downmix");
}

void test_controllers_and_join_prompt() {
    std::uint32_t out = 0;
    expect(remap_pad_slot_logic(true, true, 0, 0, 2, out) && out == 2, "guest slot 0 -> pad 2");
    expect(!remap_pad_slot_logic(true, true, 1, 0, 2, out), "guest slot 1 disconnected");
    expect(remap_pad_slot_logic(false, false, 1, 0, 2, out) && out == 1, "inactive passthrough");

    std::array<RawGamepadSample, 4> samples{};
    samples[0] = {true, 42, 0x1000, 0, 0, 0, 0, 0, 0};
    samples[1] = samples[0];
    deduplicate_xinput_samples(samples);
    expect(samples[0].connected && !samples[1].connected, "duplicate ghost pad filtered");

    ControllerAssignmentManager mgr;
    std::vector<ControllerTransition> trans;
    mgr.update({true, true, false, false}, {true, true, false, false}, &trans);
    expect(mgr.get_player_pad(0) == 0 && mgr.get_player_pad(1) == 1, "initial 2P pad ownership");
    trans.clear();
    mgr.update({true, true, false, false}, {true, false, false, false}, &trans);
    expect(mgr.get_player_pad(1) == kUnassignedPad && !mgr.is_player_connected(1), "disconnected pad unassigned");
    mgr.update({true, true, false, false}, {true, false, true, false}, &trans);
    expect(mgr.get_player_pad(1) == 2 && mgr.is_player_connected(1), "new pad fills lowest disconnected player");

    JoinPromptStateMachine jp;
    expect(jp.update_slot(1, true, 0x0010, 100, true, 1) == JoinPromptEvent::prompt_arm, "first START arms");
    expect(jp.update_slot(1, true, 0x0010, 200, true, 1) == JoinPromptEvent::none, "held START ignored");
    expect(jp.update_slot(1, true, 0x0000, 300, true, 1) == JoinPromptEvent::none, "release START");
    expect(jp.update_slot(1, true, 0x0010, 400, true, 1) == JoinPromptEvent::confirmed, "second START confirms");
    jp.complete_spawn_dispatch();
    expect(jp.state() == JoinPromptState::idle, "dispatch resets to idle");
    expect(should_poll_start_to_join(true, true, 1, false) && !should_poll_start_to_join(false, true, 1, false), "START poll gating");
}

void test_press_latch_and_cursor() {
    PressLatchSource src;
    PressLatchReader reader;
    expect(reader.apply(0, src, 100) == 0, "prime reader");
    src.sample(0x0010);
    src.sample(0);
    expect(reader.apply(0, src, 120) == 0x0010, "quick tap preserved across frames");
    expect(reader.apply(0, src, 130) == 0, "tap clears after hold_ms");
    expect(guest_blocks_cursor_mutation(true) && !guest_blocks_cursor_mutation(false), "guest cursor mutation guard");
    expect(pointer_moved_in_viewport(10, 10, 100, 100, 1, 0), "in-viewport move accepted");
    expect(!pointer_moved_in_viewport(-1, 10, 100, 100, 1, 0), "out-of-viewport move ignored");
}

void test_game_instance_leases_and_guards() {
    const auto dir = std::filesystem::path(L"C:\\ReSkateTest\\Instance_") / std::to_wstring(GetCurrentProcessId());
    expect(!gi::host_running(dir) && !gi::running(dir) && !gi::mods_ready(dir), "initial state clean");

    {
        auto host = gi::claim_lease(dir);
        expect(static_cast<bool>(host), "host lease acquired");
        expect(gi::host_running(dir) && gi::running(dir), "host reported running");
        expect(!gi::claim_lease(dir), "duplicate host lease rejected");

        auto ready = gi::mark_mods_ready_lease(dir);
        expect(static_cast<bool>(ready) && gi::mods_ready(dir), "mods ready lease published");
    }
    expect(!gi::host_running(dir) && !gi::running(dir) && !gi::mods_ready(dir), "host and mods ready released");

    {
        auto g1 = gi::claim_guest_lease(dir, 1);
        expect(static_cast<bool>(g1), "guest slot 1 acquired");
        expect(!gi::host_running(dir) && gi::guest_running(dir, 1) && gi::running(dir),
               "running() stays true when only guest is alive");
        expect(!gi::claim_guest_lease(dir, 1), "duplicate guest slot 1 rejected");
        expect(!gi::claim_lease(dir), "new host blocked while guest is alive");

        auto g2 = gi::claim_guest_lease(dir, 2);
        expect(static_cast<bool>(g2) && gi::guest_running(dir, 2), "guest slot 2 acquired concurrently");
        expect(!gi::claim_guest_lease(dir, 0) && !gi::claim_guest_lease(dir, 4), "out-of-range slots rejected");
    }
    expect(!gi::running(dir), "all guest leases released");

    {
        gi::MergeGuard first(dir, 0);
        expect(static_cast<bool>(first), "first merge guard acquired");
        bool second_acquired = true;
        std::thread worker([&] {
            gi::MergeGuard second(dir, 0);
            second_acquired = static_cast<bool>(second);
        });
        worker.join();
        expect(!second_acquired, "second merge guard blocked across threads while held");
    }
    {
        gi::MergeGuard after(dir, 0);
        expect(static_cast<bool>(after), "merge guard acquired after release");
    }
}

void test_paths_guards_and_helpers() {
    expect(!paths::parse_guest_slot(L"Skate.exe").has_value(), "host cmdline has no guest slot");
    expect(!paths::parse_guest_slot(L"\"C:\\Games\\-splitscreen-guest\\Skate.exe\"").has_value(),
           "install path containing -splitscreen-guest must not classify host as guest");
    expect(!paths::parse_guest_slot(L"\"C:\\Games\\Skate.exe\" -splitscreen-guest-extra -slot 2").has_value(),
           "flag prefix match must be rejected");
    expect(paths::parse_guest_slot(L"\"C:\\Games\\Skate.exe\" -splitscreen-guest -slot 2") == 2,
           "parse guest slot 2");
    expect(paths::parse_guest_slot(L"Skate.exe -splitscreen-guest -slot 99") == 3, "clamp guest slot to max 3");
    expect(paths::parse_guest_slot(L"Skate.exe -splitscreen-guest -slot 2abc") == 1,
           "malformed slot falls back to min slot");
    expect(paths::guest_game_root(L"C:\\Data", 2) == std::filesystem::path(L"C:\\Data\\Splitscreen\\GuestProfile_2\\Game"), "guest game root");
    expect(paths::parse_guest_env_flag(L"1"), "exact '1' env flag accepted");
    expect(!paths::parse_guest_env_flag(L"10"), "'10' env flag rejected");
    expect(!paths::parse_guest_env_flag(L"1false"), "'1false' env flag rejected");
    expect(!paths::parse_guest_env_flag(L"0"), "'0' env flag rejected");
    expect(!paths::parse_guest_env_flag(L""), "empty env flag rejected");

    const auto off1 = compute_slot_spawn_offset(0.0f, 1, 2.0f);
    const auto off2 = compute_slot_spawn_offset(0.0f, 2, 2.0f);
    const auto off3 = compute_slot_spawn_offset(0.0f, 3, 2.0f);
    expect(std::fabs(off1.x - 2.0f) < 0.01f && std::fabs(off2.x + 2.0f) < 0.01f && std::fabs(off3.z + 2.0f) < 0.01f, "slot spawn offsets");
    expect(!is_tab_allowed_for_guest("", false), "empty tab label fails closed");
    expect(is_tab_allowed_for_guest("MAP") && is_tab_allowed_for_guest("ID_MENU_MAP") &&
               is_tab_allowed_for_guest("SKATER") && is_tab_allowed_for_guest("ID_MENU_MYSTUFF") &&
               is_tab_allowed_for_guest("ID_MENU_EXTRAS") && is_tab_allowed_for_guest("Customize"),
           "guest tab filter allows map and customization");
    expect(!is_tab_allowed_for_guest("STORE") && !is_tab_allowed_for_guest("ID_MENU_STORE") &&
               !is_tab_allowed_for_guest("SOCIAL") && !is_tab_allowed_for_guest("ID_MENU_SOCIAL") &&
               !is_tab_allowed_for_guest("HUB") && !is_tab_allowed_for_guest("ID_MENU_HUB") &&
               !is_tab_allowed_for_guest("Multiplayer") && !is_tab_allowed_for_guest("Mod Options") &&
               !is_tab_allowed_for_guest("Mod Manager") && !is_tab_allowed_for_guest("Splitscreen") &&
               !is_tab_allowed_for_guest("SkatePass"),
           "guest tab filter blocks store, social, hub, and host tabs");
    expect(is_tab_allowed_for_guest("Custom Hub", true), "guest tab filter allows plugin tabs");
    expect(is_settings_row_allowed_for_guest("Drop Out") && !is_settings_row_allowed_for_guest("Account"), "guest settings filter");

    const std::vector<std::string> empty_infos(5);
    expect(find_stock_customization_tab_index(
               {"Map", "ID_MENU_HUB", "", "ID_MENU_STORE", "ID_MENU_SOCIAL"}, empty_infos) == 2u,
           "stock 5-tab customization index detected at 2");
    expect(!find_stock_customization_tab_index(
                {"Map", "Other", "", "ID_MENU_STORE", "ID_MENU_SOCIAL"}, empty_infos).has_value(),
           "missing Hub anchor rejects stock customization detection");
    expect(!find_stock_customization_tab_index(
                {"", "ID_MENU_HUB", "", "ID_MENU_STORE", "ID_MENU_SOCIAL"}, empty_infos).has_value(),
           "multiple empty labels reject stock customization detection");

    const std::vector<std::vector<std::string>> english_side_menu{
        {"Skatepedia"}, {"Settings"}, {"Quit"},
    };
    expect(is_side_menu_list(english_side_menu), "English side menu recognized");
    const std::vector<std::vector<std::string>> localized_side_menu{
        {"ID_MENU_SKATEPEDIA"}, {"ID_SETTINGS_MAIN", "Parametres"}, {"ID_MENU_QUIT", "Quitter"},
    };
    expect(is_side_menu_list(localized_side_menu), "Localized side menu recognized via ID keys");
    const std::vector<std::vector<std::string>> settings_subpage{
        {"ID_SETTINGS_GRAPHICS"}, {"ID_SETTINGS_AUDIO"},
    };
    expect(!is_side_menu_list(settings_subpage), "Settings subpage without anchor is not misidentified");
    expect(!is_guest_side_menu_row_blocked({"Skatepedia"}), "Skatepedia allowed");
    expect(!is_guest_side_menu_row_blocked({"Drop Out"}), "Drop Out allowed");
    expect(!is_guest_side_menu_row_blocked({"ID_DROP_OUT", "Abandonner"}), "localized Drop Out allowed");
    expect(!is_guest_side_menu_row_blocked({"Quit"}), "Quit allowed");
    expect(is_guest_side_menu_row_blocked({"Settings"}), "English Settings blocked");
    expect(is_guest_side_menu_row_blocked({"Parametres"}), "French Settings blocked via allowlist");
    expect(is_guest_side_menu_row_blocked({"Einstellungen"}), "German Settings blocked via allowlist");

    expect(is_expected_game_executable(L"C:\\Games\\Skate\\Skate.exe") && !is_expected_game_executable(L"C:\\evil.exe"), "exe check");
    expect(half_affinity_mask(0xFFull, false) == 0, "no affinity split under 16 threads");
    expect(half_affinity_mask(0xFFFFull, false) == 0x00FFull && half_affinity_mask(0xFFFFull, true) == 0xFF00ull, "16-thread split");
    expect(evaluate_remote_init_result(RemoteWaitStatus::completed, 1).ok, "remote init ok");
    expect(!evaluate_remote_init_result(RemoteWaitStatus::completed, 0).ok, "remote init false fails");
    expect(!evaluate_remote_init_result(RemoteWaitStatus::timed_out, 1).ok, "remote init timeout fails");
    expect(is_virtual_loopback_guest_id(0x0110000100000002ull) && !is_virtual_loopback_guest_id(76561198000000000ull), "virtual loopback id");
    expect(should_teardown_loopback_session_on_dropout(1, 0, false, true, false), "teardown loopback on last dropout");
    expect(is_online_multiplayer_blocking_splitscreen(true, false, false, 0, false), "online session blocks splitscreen");
    expect(!is_online_multiplayer_blocking_splitscreen(true, false, true, 1, false), "own loopback host does not block");
    expect(should_guest_exit_on_level_transition(true, 24u) && !should_guest_exit_on_level_transition(false, 24u), "guest exit on shutdown state");

    const wchar_t raw_env[] = L"=C:=C:\\foo\0=ExitCode=00000000\0FOO=BAR\0\0";
    const auto parsed = parse_environment_block(raw_env);
    expect(parsed.count(L"=C:") == 1 && parsed.count(L"=ExitCode") == 0 && parsed.at(L"FOO") == L"BAR", "env block parsing");

    // Profile container redirect, graphics options/FPS helpers, online lockout & presence.
    expect(redirect_splitscreen_profile_path(L"C:\\data\\2\\skate.T\\DATA", true, false, false) ==
           L"C:\\data\\2\\splitscreen.T\\DATA", "profile redirect skate.T");
    expect(redirect_splitscreen_profile_path(L"C:\\data\\2\\skate.\u2122\\DATA", true, false, false) ==
           L"C:\\data\\2\\splitscreen.T\\DATA", "profile redirect skate.TM");
    expect(redirect_splitscreen_profile_path(L"C:\\data\\2\\skate.T\\DATA", false, false, false).empty(),
           "profile redirect off");
    expect(redirect_splitscreen_profile_path(L"C:\\data\\2\\skate.T\\DATA", true, true, false).empty(),
           "profile redirect skipped on guest");
    expect(redirect_splitscreen_profile_path(L"C:\\data\\2\\skate.T\\DATA", true, false, true).empty(),
           "profile redirect skipped on bypass");
    expect(select_singleplayer_options_source("live", "disk") == "live", "prefer live SP options");
    expect(select_singleplayer_options_source("", "disk") == "disk", "fallback disk SP options");
    expect(strip_splitscreen_only_options("VSync;v_sync_off|SplitscreenTargetFPS;90|SplitscreenHDR_M1;1|Mesh Quality;mesh_quality_high") ==
           "VSync;v_sync_off|Mesh Quality;mesh_quality_high", "strip splitscreen-only options");
    expect(guest_options_to_write("host_opts", "fallback") == "host_opts", "guest options prefer host");
    expect(guest_options_to_write("", "fallback") == "fallback", "guest options fallback");
    expect(parse_clamped_target_fps_int("15 FPS") == 30u && parse_clamped_target_fps_int("500 FPS") == 240u &&
           parse_clamped_target_fps_int("90 FPS") == 90u && parse_clamped_target_fps_int("bogus") == 60u, "fps clamp");
    expect(normalize_target_framerate("144") == "144 FPS", "fps normalize");
    expect(is_valid_target_framerate_input("60 FPS") && is_valid_target_framerate_input("120") &&
           !is_valid_target_framerate_input("15 FPS") && !is_valid_target_framerate_input("60;rm") &&
           !is_valid_target_framerate_input("300 FPS"), "fps input validation");
    expect(std::string_view(sim_tier_key_for_fps(30u)) == "target_30_sim" &&
           std::string_view(sim_tier_key_for_fps(60u)) == "target_60_sim", "sim tier key");
    expect(preset_to_level("Low") == 0 && preset_to_level("Medium") == 1 &&
           preset_to_level("High") == 2 && preset_to_level("Ultra") == 3, "preset to level");
    expect(is_session_command_allowed("host", "", 0, false), "host allowed in 1P");
    expect(!is_session_command_allowed("host", "25200", 1, false), "host blocked with active guest");
    expect(!is_session_command_allowed("join", "127.0.0.1:25200", 1, false), "string join loopback bypass blocked");
    expect(!is_session_command_allowed("join-lobby", "123", 0, true), "guest join-lobby blocked");
    expect(is_session_command_allowed("stop", "", 1, false) && is_session_command_allowed("tp", "1", 0, true),
           "stop and tp allowed in splitscreen");
    expect(should_suppress_online_presence(1, false) && should_suppress_online_presence(0, true) &&
           !should_suppress_online_presence(0, false), "suppress online presence");
    expect(!should_allow_incoming_online_invite(1, false) && !should_allow_incoming_online_invite(0, true) &&
           should_allow_incoming_online_invite(0, false), "block incoming invites");
}

void test_scaling_model() {
    expect(!compute_scaling_profile(false, 1, 16, 12000, false).active, "1P host scaling inactive");
    const auto g4 = compute_scaling_profile(true, 4, 16, 12000, false);
    expect(g4.active && g4.worker_threads == 4u && g4.mesh_pool_mb == 520u && g4.skip_mipmap_count == 1u &&
               g4.disable_guest_replay && g4.disable_distant_shadow_cache, "4P guest scaling profile");
    const auto g2_custom = compute_scaling_profile(true, 2, 16, 12000, true);
    expect(g2_custom.texture_pool_mb >= 640u && !g2_custom.instant_unloading, "2P guest custom map floor");
    expect(should_use_compact_guest_pools(true, false, false) &&
               !should_use_compact_guest_pools(false, false, false) &&
               !should_use_compact_guest_pools(true, true, false) &&
               !should_use_compact_guest_pools(true, false, true), "compact guest pools gating");

    const auto mesh_4p_8gb = compute_splitscreen_custom_mesh_pool_kb(4u, 719ull << 20, 8ull << 30);
    expect(mesh_4p_8gb == 896u * 1024u, "4P 8GB custom mesh pool clamps to 896 MB");
    const auto mesh_2p_16gb = compute_splitscreen_custom_mesh_pool_kb(2u, 719ull << 20, 16ull << 30);
    expect(mesh_2p_16gb > 532960u && mesh_2p_16gb <= 1536u * 1024u, "2P 16GB custom mesh pool scales above stock");

    const auto cas = compute_archive_open_flags(L"C:\\data\\layout.cas", 0x80000000u, kWin32OpenExisting,
        0, kWin32FileFlagSequentialScan);
    expect(cas.modified && (cas.share_mode & kWin32FileShareRead) != 0 &&
               (cas.flags_and_attributes & kWin32FileFlagRandomAccess) != 0 &&
               (cas.flags_and_attributes & kWin32FileFlagSequentialScan) == 0, "archive open flags tuned");
    const auto non_cas = compute_archive_open_flags(L"C:\\data\\save.dat", 0x80000000u, kWin32OpenExisting,
        0, kWin32FileFlagSequentialScan);
    expect(!non_cas.modified, "non-archive open flags untouched");
    const auto cas_write = compute_archive_open_flags(L"C:\\data\\layout.cas", kWin32GenericWrite, kWin32OpenExisting,
        0, kWin32FileFlagSequentialScan);
    expect(!cas_write.modified, "archive write flags untouched");

    expect(!should_trim_working_set(true, 2000, 1000, 8192.0, true), "trim debounce");
    expect(should_trim_working_set(true, 5000, 1000, 512.0, true), "trim on transition");
    expect(!should_trim_working_set(true, 60000, 1000, 1024.0, false), "skip periodic trim below watermark");
    expect(should_trim_working_set(true, 60000, 1000, 5000.0, false), "periodic trim above watermark");
    expect(should_trim_on_level_transition_state(true, false, 14u) &&
               !should_trim_on_level_transition_state(true, false, 9u), "trim only on leaving state 14");

    expect(should_reclamp_texture_pool_kb(300000u, 262144u, true), "reclamp on policy change");
    expect(!should_reclamp_texture_pool_kb(300000u, 262144u, false), "do not thrash modest expansion");
    expect(should_reclamp_texture_pool_kb(1440000u, 262144u, false), "reclamp huge TierManager drift");

    expect(is_map_switch_pending_for_slot(true, 1, 1) && is_map_switch_pending_for_slot(true, 1, 2) &&
               !is_map_switch_pending_for_slot(true, 1, 0), "map switch pending slot ordering");
    expect(should_run_scaling_enforcement(true, true, true, false) &&
               !should_run_scaling_enforcement(true, true, true, true) &&
               !should_run_scaling_enforcement(true, false, true, false), "pause scaling during map switch");
    expect(!should_apply_gi_throttle(true, false, false, 5000, 0) &&
               !should_apply_gi_throttle(true, true, true, 5000, 0) &&
               !should_apply_gi_throttle(true, true, false, 4999, 5000) &&
               should_apply_gi_throttle(true, true, false, 5000, 5000), "gi throttle waits for load settle cooldown");
    expect(float_setting_matches("60.00", 60.0f) && !float_setting_matches("abc", 60.0f), "float setting parse");
}

void test_pacer_model() {
    expect(parse_pacer_target_fps("Uncapped") == 0.0 && parse_pacer_target_fps("120 FPS") == 120.0 &&
               parse_pacer_target_fps("10 FPS") == 30.0, "parse pacer target fps");

    const auto a2 = compute_pacer_slot_assignment({true, false, true, false}, 2);
    expect(a2.active_players == 2u && a2.slot_ordinal == 1u, "dense ordinal after dropout");

    constexpr std::int64_t qpc_freq = 10'000'000;
    const auto d0 = compute_pacer_deadline(1'000'000, qpc_freq, 0, 0, 60.0, 0, 2, true, false);
    const auto d1 = compute_pacer_deadline(1'000'000, qpc_freq, 0, 0, 60.0, 1, 2, true, false);
    expect(d0.should_wait && d1.should_wait && d0.deadline_qpc != d1.deadline_qpc, "staggered deadlines");
    const auto c0 = compute_pacer_deadline(1'000'000, qpc_freq, 0, 0, 60.0, 0, 2, true, true);
    const auto c1 = compute_pacer_deadline(1'000'000, qpc_freq, 0, 0, 60.0, 1, 2, true, true);
    expect(c0.deadline_qpc == c1.deadline_qpc, "shared-monitor tile coalesces present deadlines");
    expect(compute_hybrid_wait_sleep_100ns(50000, qpc_freq, 1200) < 0, "hybrid sleep reserves spin margin");
    expect(compute_hybrid_wait_sleep_100ns(5000, qpc_freq, 1200) == 0, "hybrid sleep skips short wait");

    RollingWorkTracker tracker;
    for (int i = 0; i < 4; ++i) tracker.push(10.0f);
    expect(!tracker.compute().valid, "tracker needs 5 samples");
    for (int i = 0; i < 10; ++i) tracker.push(static_cast<float>(10 + i));
    const auto stats = tracker.compute();
    expect(stats.valid && stats.p99_ms >= stats.avg_ms, "rolling work tracker stats");

    std::array<PeerPacerSample, 4> lagging{};
    lagging[0] = {42.0, 23.0, true, true};
    lagging[1] = {60.0, 8.0, true, true};
    const auto eq_lag = compute_equalized_pacer_fps(60.0, {true, true, false, false}, lagging, 60.0);
    expect(eq_lag.lag_protection && eq_lag.ceiling_fps < 60.0, "lag protection pulls ceiling down");

    std::array<PeerPacerSample, 4> recovering{};
    recovering[0] = {58.0, 10.0, true, true};
    recovering[1] = {58.0, 10.0, true, true};
    const auto eq_rec = compute_equalized_pacer_fps(60.0, {true, true, false, false}, recovering, 48.0);
    expect(!eq_rec.lag_protection && eq_rec.ceiling_fps > 48.0, "elastic recovery raises ceiling");
}

void test_perf_and_map_switch_models() {
    expect(parse_cli_int_flag("Skate.exe -Thread.MaxProcessorCount 4 -Foo=12", "-Thread.MaxProcessorCount") == 4,
           "parse cli space flag");
    expect(parse_cli_int_flag("Skate.exe -Foo=12", "-foo") == 12, "parse cli equals flag ci");
    expect(!parse_cli_int_flag("Skate.exe -FooBar=12", "-Foo").has_value(), "cli prefix mismatch ignored");

    SessionFrametimeTracker ft;
    for (int i = 0; i < 99; ++i) ft.add_sample(10.0f);
    ft.add_sample(50.0f);
    const auto st = ft.compute_stats();
    expect(st.sample_count == 100 && st.max_ms == 50.0 && st.low_1pct_ms == 50.0 && st.avg_fps > 90.0,
           "frametime tracker exact percentiles");
    PerfSummaryData summary{};
    summary.instance_label = "P2";
    summary.frametime = st;
    summary.target_fps = 60;
    const auto line = format_perf_summary_line(summary);
    expect(line.find("instance=P2") != std::string::npos && line.find("target_fps=60") != std::string::npos,
           "perf summary line format");

    expect(should_reapply_display_for_swapchain_drift(true, true, 960, 540, 1920, 1080, 10000, 0, 2000, 5000, 2000),
           "swapchain drift triggers reapply");
    expect(!should_reapply_display_for_swapchain_drift(true, true, 960, 540, 968, 540, 10000, 0, 2000, 5000, 2000),
           "swapchain within 16px tolerance ignored");
    expect(!should_reapply_display_for_swapchain_drift(true, true, 960, 540, 1920, 1080, 6000, 0, 2000, 5000, 2000),
           "swapchain settle window respected");

    expect(should_skip_redundant_splitscreen_map_load(true, true, "Levels/SanVan", "LM1", "levels/sanvan", "lm1"),
           "redundant map load skipped");
    expect(!should_skip_redundant_splitscreen_map_load(false, true, "Levels/SanVan", "", "Levels/SanVan", ""),
           "1P reload not skipped");

    expect(next_sequential_map_switch_slot(false, {true, true, true, false}, {false, false, false, false}) == 0,
           "host loads first");
    expect(next_sequential_map_switch_slot(true, {true, true, true, false}, {true, false, false, false}) == 1,
           "P2 loads second");
    expect(next_sequential_map_switch_slot(true, {true, true, true, false}, {true, true, false, false}) == 2,
           "P3 loads third");
    expect(next_sequential_map_switch_slot(true, {true, true, true, false}, {true, true, true, false}) == -1,
           "all ready returns -1");
    expect(should_defer_guest_map_switch(true, true, false, 2, true, 1, 5, 5, true, 1000, 0),
           "guest defers while earlier slot active");
    expect(!should_defer_guest_map_switch(true, true, false, 2, true, 2, 5, 5, true, 1000, 0),
           "guest proceeds on its turn");

    expect(!should_unblock_world_partition_load_state(0, true, true, true, false, 2000, 1000),
           "custom map WP waits min settle");
    expect(should_unblock_world_partition_load_state(0, true, true, true, false, 5000, 1000),
           "custom map WP unblocks after min settle");
    expect(!should_unblock_world_partition_load_state(0, true, true, true, true, 5000, 1000),
           "custom map WP waits while subworlds load");
    expect(should_unblock_world_partition_load_state(0, true, true, true, true, 9000, 1000),
           "custom map WP unblocks at max settle");
    expect(can_dismiss_loading_screen_for_transition_state(false, 9) &&
               can_dismiss_loading_screen_for_transition_state(true, 2) &&
               !can_dismiss_loading_screen_for_transition_state(true, 3),
           "transition manager dismiss guard");
    expect(!should_check_stuck_loading_screen(true, true, 10000, 1000, 0) &&
               should_check_stuck_loading_screen(true, true, 17000, 1000, 0) &&
               !should_check_stuck_loading_screen(true, true, 18000, 1000, 17000),
           "stuck loading screen check timing");
}

} // namespace

int main() {
    try {
        test_allowlists();
        test_viewports_and_monitors();
        test_audio_matrix();
        test_controllers_and_join_prompt();
        test_press_latch_and_cursor();
        test_game_instance_leases_and_guards();
        test_paths_guards_and_helpers();
        test_scaling_model();
        test_pacer_model();
        test_perf_and_map_switch_models();
        std::cout << "All splitscreen unit tests passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
