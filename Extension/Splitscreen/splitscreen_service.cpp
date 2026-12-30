#include "splitscreen_service.h"
#include "splitscreen_model.h"
#include "splitscreen_pacer_model.h"
#include "splitscreen_internal.h"
#include "Extension/Boot/offline_steam.h"
#include "Extension/Boot/user_data_redirect.h"
#include "Extension/Multiplayer/Session/session.h"
#include "Extension/Rendering/graphics_labels.h"
#include "Extension/Scripting/lua_startup.h"
#include "Extension/Settings/named_settings.h"
#include "Extension/UI/Overlay/input_capture.h"
#include "Extension/UI/Overlay/overlay.h"
#include "Extension/World/loading_screen.h"
#include "Engine/Core/Log/logging.h"
#include "Engine/Game/Multiplayer/session_tools.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <vector>
#include <Windows.h>
#include <XInput.h>

#ifndef PROCESS_POWER_THROTTLING_CURRENT_VERSION
typedef struct _PROCESS_POWER_THROTTLING_STATE {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} PROCESS_POWER_THROTTLING_STATE, *PPROCESS_POWER_THROTTLING_STATE;
#define PROCESS_POWER_THROTTLING_CURRENT_VERSION 1
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

namespace dingosdk::splitscreen {
using namespace detail;

bool init(std::uintptr_t base) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (c.initialized) return true;

    c.base = base;
    parse_command_line(c);

    // Host single-player boot stays untouched: zero Job Object, IPC mapping, focus hooks, or threads.
    if (c.is_guest) {
        using PFN_SetProcessInformation = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD);
        if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll")) {
            if (auto pfn = reinterpret_cast<PFN_SetProcessInformation>(GetProcAddress(k32, "SetProcessInformation"))) {
                PROCESS_POWER_THROTTLING_STATE throttling{};
                throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
                throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
                throttling.StateMask = 0;
                pfn(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));
            }
        }
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        const auto read_env_dim = [](const wchar_t* name) noexcept -> int {
            wchar_t buf[32]{};
            const DWORD len = GetEnvironmentVariableW(name, buf, 32);
            if (len == 0 || len >= 32) return 0;
            const unsigned long v = std::wcstoul(buf, nullptr, 10);
            return (v > 0 && v <= 16384UL) ? static_cast<int>(v) : 0;
        };
        const int init_w = read_env_dim(L"RESKATE_WINDOW_WIDTH");
        const int init_h = read_env_dim(L"RESKATE_WINDOW_HEIGHT");
        if (init_w > 0 && init_h > 0) {
            c.last_applied_guest_w = init_w;
            c.last_applied_guest_h = init_h;
        }
        partition_cpu(true);

        c.ipc_file = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"Local\\ReSkateSplitscreenIPC");
        if (c.ipc_file) {
            c.ipc_state = reinterpret_cast<SplitscreenIPCState*>(
                MapViewOfFile(c.ipc_file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SplitscreenIPCState)));
            if (c.ipc_state && c.ipc_state->magic == kIpcMagic && c.ipc_state->version == kIpcVersion) {
                c.last_ipc_sequence = c.ipc_state->sequence;
                c.layout = c.ipc_state->layout;
                c.audio_mode = c.ipc_state->audio_mode;
                c.audio_inverted = c.ipc_state->audio_inverted;
                c.host_monitor_index = c.ipc_state->host_monitor_index;
                for (std::size_t i = 0; i < 4; ++i) c.player_monitors[i] = c.ipc_state->player_monitors[i];
                for (std::size_t m = 0; m < kMaxMonitors; ++m) c.monitor_layouts[m] = c.ipc_state->monitor_layouts[m];
                c.verbose_logging = c.verbose_logging || c.ipc_state->verbose_logging;
                c.show_fps = c.ipc_state->show_fps;
                c.splitscreen_profile_active = c.ipc_state->splitscreen_profile_active;
                if (c.ipc_state->graphics_preset[0] != '\0') {
                    c.graphics_preset = std::string(canonical_graphics_preset(c.ipc_state->graphics_preset));
                }
                if (c.ipc_state->target_framerate[0] != '\0') {
                    c.target_framerate = normalize_target_framerate(c.ipc_state->target_framerate);
                }
                if (c.ipc_state->options_str[0] != '\0') {
                    c.options_str = c.ipc_state->options_str;
                }
                for (std::size_t m = 0; m < kMaxMonitors; ++m) {
                    c.monitor_hdr[m] = c.ipc_state->monitor_hdr[m];
                }
                if (c.ipc_state->pacer_epoch_qpc != 0) {
                    g_pacer_epoch_qpc.store(c.ipc_state->pacer_epoch_qpc, std::memory_order_relaxed);
                }
                c.hdr_initialized = true;
                g_show_fps.store(c.show_fps, std::memory_order_relaxed);
                c.pending_preset_update.store(true, std::memory_order_relaxed);
                c.pending_fps_update.store(true, std::memory_order_relaxed);
            }
        }

        start_protoinput_focus_loop();
        logging::log(logging::Level::info, logging::Channel::runtime,
            "[Splitscreen] Initialized guest instance (slot: {}, pad: {}, layout: {})",
            c.guest_slot, c.guest_pad_slot, layout_name(c.layout));
    }

    c.initialized = true;
    sync_atomics(c);
    return true;
}

namespace {
bool float_setting_near(const std::string& raw, float expected) noexcept {
    char* end = nullptr;
    const float value = std::strtof(raw.c_str(), &end);
    return end != raw.c_str() && std::isfinite(value) && std::fabs(value - expected) <= 0.5f;
}
} // namespace

void tick(std::uintptr_t base, std::uintptr_t client, bool ready, bool skater_live) noexcept {
    // Fast path for normal single-player / online play: zero polling, locks, or hooks.
    auto& c_fast = ctx();
    const bool is_guest_now = g_is_guest.load(std::memory_order_relaxed);
    const bool ss_active_now = g_splitscreen_active.load(std::memory_order_relaxed);
    const bool unfocused_now = g_unfocused_render_enabled.load(std::memory_order_relaxed);
    const bool enabled_now = g_splitscreen_enabled.load(std::memory_order_relaxed);
    const bool pending_restore = c_fast.pending_restore_host.load(std::memory_order_relaxed);
    const bool pending_loopback = c_fast.pending_start_loopback.load(std::memory_order_acquire);
    if (!is_guest_now && !ss_active_now && !unfocused_now && !enabled_now && !pending_restore && !pending_loopback) {
        return;
    }

    // Lightweight solo START-to-join poll: zero focus hooks, DXGI changes, IPC, threads, or audio changes.
    if (!is_guest_now && !ss_active_now && !unfocused_now && !pending_restore && !pending_loopback) {
        std::uint32_t solo_spawn_pad = kUnassignedPad;
        {
            auto& c = ctx();
            std::lock_guard lock(c.mutex);
            if (!c.initialized || !c.enabled || !ready) return;
            c.tick_thread_id = GetCurrentThreadId();
            const auto xinput_fn = get_xinput_fn();
            if (!xinput_fn) return;
            const auto now_ms = current_time_ms();
            (void)c.join_prompt.check_timeout(now_ms);
            const bool online_blocked = is_online_session_blocking_splitscreen();
            const bool singleplayer_ok = !online_blocked && is_singleplayer_freeskate();
            std::array<bool, 4> connected{};
            std::array<std::uint16_t, 4> buttons{};
            for (std::uint32_t pad = 0; pad < 4; ++pad) {
                XINPUT_STATE state{};
                DWORD res = ERROR_DEVICE_NOT_CONNECTED;
                { overlay::detail::OverlayInputAccess access; res = xinput_fn(pad, &state); }
                if (res == ERROR_SUCCESS) {
                    connected[pad] = true;
                    buttons[pad] = state.Gamepad.wButtons;
                }
            }
            (void)c.controller_mgr.update({true, false, false, false}, connected);
            const std::uint32_t p1_pad = c.controller_mgr.get_player_pad(0);
            g_p1_pad.store(p1_pad, std::memory_order_relaxed);
            for (std::uint32_t pad = 0; pad < 4; ++pad) {
                if (pad == p1_pad) continue;
                const auto evt = c.join_prompt.update_slot(
                    pad, connected[pad], buttons[pad], now_ms, singleplayer_ok, 1u);
                if (evt == JoinPromptEvent::blocked_by_guard) {
                    overlay::notify(overlay::NoticeLevel::warning, "Splitscreen",
                        online_blocked ? std::string(kOnlineBlocksSplitscreenToast)
                                       : "Splitscreen can only be initiated in singleplayer freeskate.");
                } else if (evt == JoinPromptEvent::prompt_arm) {
                    overlay::notify(overlay::NoticeLevel::info, "Splitscreen",
                        "Player 2: press START again to join");
                } else if (evt == JoinPromptEvent::confirmed) {
                    solo_spawn_pad = pad;
                    c.join_prompt.complete_spawn_dispatch();
                    break;
                }
            }
        }
        if (solo_spawn_pad != kUnassignedPad) spawn_guest(1u, solo_spawn_pad);
        return;
    }

    if (c_fast.pending_start_loopback.exchange(false, std::memory_order_acq_rel)) {
        start_local_loopback_host_on_client_thread();
    }

    if (!g_is_guest.load(std::memory_order_relaxed)) {
        poll_host_xinput_authoritative();
    } else if (!original_get_foreground_window.load(std::memory_order_acquire)) {
        install_focus_hooks();
    }

    std::uint32_t spawn_target_slot = 0;
    std::uint32_t spawn_target_pad = 0;
    bool do_restore_host = false;
    bool do_tile_windows = false;
    bool do_check_z_order = false;
    HWND guest_retile_wnd = nullptr;
    bool guest_retile_dirty_style = false;
    RECT guest_target_r{};
    bool guest_apply_res = false;
    int guest_res_w = 0;
    int guest_res_h = 0;
    bool guest_try_join = false;
    std::uint64_t join_host_id = 0;
    std::uint64_t join_secret = 0;
    std::uint16_t join_port = 0;
    std::array<std::uint8_t, 16> join_token{};
    std::uint32_t join_guest_slot = 1;
    std::vector<std::uint32_t> requested_dropout_slots;
    std::vector<std::uint32_t> teleport_slots;
    struct SnapItem { HWND wnd{}; bool dirty_style{}; RECT rect{}; };
    std::vector<SnapItem> snap_items;
    HWND snap_host_wnd = nullptr;
    bool snap_host_dirty_style = false;
    RECT snap_host_rect{};
    bool verbose_changed = false;
    bool new_verbose_val = false;
    bool scaling_is_guest = false;
    std::uint32_t scaling_active_players = 1;
    bool do_check_stuck_loading_screen = false;
    bool do_perf_tick = false;
    PerfContextSnapshot perf_snap{};
    SplitscreenIPCState* eq_ipc = nullptr;
    std::uint32_t eq_slot = 0;
    std::array<bool, 4> eq_active_slots{true, false, false, false};
    std::string eq_target_fps;

    {
        auto& c = ctx();
        std::lock_guard lock(c.mutex);
        if (!c.initialized) return;
        c.tick_thread_id = GetCurrentThreadId();
        ++c.tick_count;

        static bool s_was_skater_live = false;
        static std::uint64_t s_skater_live_since_ms = 0;
        static std::uint64_t s_last_stuck_loadscreen_check_ms = 0;
        const bool world_live = ready && skater_live;
        const bool became_live = !s_was_skater_live && world_live;
        s_was_skater_live = world_live;
        if (became_live) {
            s_skater_live_since_ms = GetTickCount64();
            s_last_stuck_loadscreen_check_ms = 0;
        } else if (!world_live) {
            s_skater_live_since_ms = 0;
            s_last_stuck_loadscreen_check_ms = 0;
        } else {
            const std::uint64_t check_now_ms = GetTickCount64();
            if (should_check_stuck_loading_screen(
                    is_splitscreen_active_ctx(c), world_live, check_now_ms,
                    s_skater_live_since_ms, s_last_stuck_loadscreen_check_ms)) {
                s_last_stuck_loadscreen_check_ms = check_now_ms;
                do_check_stuck_loading_screen = true;
            }
        }

        // Self-heal DX12 swapchain drift after map switches or TierManager rebuilds, waiting
        // until 2s after the skater is live so loading screen dismissal is never interrupted.
        static std::uint64_t s_last_swapchain_drift_fix_ms = 0;
        const bool has_applied_tile = c.is_guest
            ? (c.last_applied_guest_w > 0 && c.last_applied_guest_h > 0)
            : ((c.windows_tiled || active_guest_count(c) > 0) && c.last_applied_host_w > 0 && c.last_applied_host_h > 0);
        if (has_applied_tile && is_splitscreen_active_ctx(c)) {
            std::uint32_t sc_w = 0;
            std::uint32_t sc_h = 0;
            perf_current_swapchain_size(sc_w, sc_h);
            const std::uint32_t target_w = static_cast<std::uint32_t>(
                c.is_guest ? c.last_applied_guest_w : c.last_applied_host_w);
            const std::uint32_t target_h = static_cast<std::uint32_t>(
                c.is_guest ? c.last_applied_guest_h : c.last_applied_host_h);
            const std::uint64_t now_ms = GetTickCount64();
            if (should_reapply_display_for_swapchain_drift(
                    true, world_live, target_w, target_h, sc_w, sc_h, now_ms, s_last_swapchain_drift_fix_ms,
                    2000u, s_skater_live_since_ms, 2000u)) {
                s_last_swapchain_drift_fix_ms = now_ms;
                logging::log(logging::Level::info, logging::Channel::runtime,
                    "[Splitscreen] Swapchain drift detected ({}x{} != expected {}x{}); re-applying tiled display resolution.",
                    sc_w, sc_h, target_w, target_h);
                if (c.is_guest) {
                    c.last_applied_guest_w = 0;
                    c.last_applied_guest_h = 0;
                } else {
                    c.last_applied_host_w = 0;
                    c.last_applied_host_h = 0;
                    c.pending_tile_windows.store(true, std::memory_order_relaxed);
                }
            }
        }

        if (c.is_guest) {
            if (!c.ipc_state) {
                if (!c.ipc_file) c.ipc_file = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"Local\\ReSkateSplitscreenIPC");
                if (c.ipc_file) {
                    c.ipc_state = reinterpret_cast<SplitscreenIPCState*>(
                        MapViewOfFile(c.ipc_file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SplitscreenIPCState)));
                }
            }
            if (c.ipc_state && c.ipc_state->magic == kIpcMagic && c.ipc_state->version == kIpcVersion) {
                if (c.guest_slot >= 1u && c.guest_slot <= 3u) {
                    c.ipc_state->peer_in_world[c.guest_slot] = (ready && skater_live) ? 1u : 0u;
                }
                if (c.ipc_state->xinput_authoritative && c.guest_slot < 4u) {
                    const std::uint32_t auth_pad = c.ipc_state->player_pads[c.guest_slot];
                    const bool auth_conn = c.ipc_state->player_pad_connected[c.guest_slot];
                    const std::uint32_t target_slot = auth_conn ? auth_pad : kUnassignedPad;
                    if (c.guest_pad_slot != target_slot) {
                        c.guest_pad_slot = target_slot;
                        sync_atomics(c);
                    }
                }
                if (c.ipc_state->sequence != c.last_ipc_sequence) {
                    c.last_ipc_sequence = c.ipc_state->sequence;
                    const auto prev_audio_mode = c.audio_mode;
                    const bool prev_inverted = c.audio_inverted;
                    const bool prev_verbose = c.verbose_logging;
                    c.audio_mode = c.ipc_state->audio_mode;
                    c.audio_inverted = c.ipc_state->audio_inverted;
                    c.verbose_logging = c.ipc_state->verbose_logging;
                    if (c.verbose_logging != prev_verbose) {
                        verbose_changed = true;
                        new_verbose_val = c.verbose_logging;
                    }
                    if (c.ipc_state->pacer_epoch_qpc != 0) {
                        g_pacer_epoch_qpc.store(c.ipc_state->pacer_epoch_qpc, std::memory_order_relaxed);
                    }
                    c.host_monitor_index = c.ipc_state->host_monitor_index;
                    bool layout_changed = (c.layout != c.ipc_state->layout);
                    bool graphics_changed = false;
                    bool show_fps_changed = (c.show_fps != c.ipc_state->show_fps);
                    c.show_fps = c.ipc_state->show_fps;
                    c.splitscreen_profile_active = c.ipc_state->splitscreen_profile_active;
                    const std::string ipc_preset(canonical_graphics_preset(c.ipc_state->graphics_preset));
                    if (c.ipc_state->graphics_preset[0] != '\0' && c.graphics_preset != ipc_preset) {
                        c.graphics_preset = ipc_preset;
                        graphics_changed = true;
                    }
                    if (c.ipc_state->target_framerate[0] != '\0') {
                        const std::string ipc_fps = normalize_target_framerate(c.ipc_state->target_framerate);
                        if (c.target_framerate != ipc_fps) {
                            c.target_framerate = ipc_fps;
                            graphics_changed = true;
                        }
                    }
                    if (c.ipc_state->options_str[0] != '\0' && c.options_str != c.ipc_state->options_str) {
                        c.options_str = c.ipc_state->options_str;
                        graphics_changed = true;
                    }
                    for (std::size_t m = 0; m < kMaxMonitors; ++m) {
                        if (c.monitor_hdr[m] != c.ipc_state->monitor_hdr[m]) {
                            c.monitor_hdr[m] = c.ipc_state->monitor_hdr[m];
                            graphics_changed = true;
                        }
                    }
                    c.hdr_initialized = true;
                    g_show_fps.store(c.show_fps, std::memory_order_relaxed);
                    if (graphics_changed) c.pending_preset_update.store(true, std::memory_order_relaxed);
                    if (show_fps_changed) c.pending_fps_update.store(true, std::memory_order_relaxed);
                    c.layout = c.ipc_state->layout;
                    for (std::size_t m = 0; m < kMaxMonitors; ++m) {
                        if (c.monitor_layouts[m] != c.ipc_state->monitor_layouts[m]) {
                            c.monitor_layouts[m] = c.ipc_state->monitor_layouts[m];
                            layout_changed = true;
                        }
                    }
                    for (std::size_t i = 0; i < 4; ++i) {
                        if (c.player_monitors[i] != c.ipc_state->player_monitors[i]) {
                            c.player_monitors[i] = c.ipc_state->player_monitors[i];
                            layout_changed = true;
                        }
                    }
                    if (layout_changed) c.windows_tiled = false;
                    sync_atomics(c);
                    const auto cur_mask = active_players_mask(c);
                    const bool mask_changed = (cur_mask != c.last_active_slots);
                    c.last_active_slots = cur_mask;
                    if (mask_changed) c.windows_tiled = false;
                    if (prev_audio_mode != c.audio_mode || prev_inverted != c.audio_inverted || mask_changed) {
                        update_audio_routing(c, true);
                    }
                }

                if (ready && !multiplayer_session_active() &&
                    c.ipc_state->host_session_active && c.ipc_state->host_loopback_port != 0 &&
                    c.ipc_state->host_steam_id != 0) {
                    static std::uint64_t s_last_join_attempt = 0;
                    const auto now_ms = current_time_ms();
                    if (now_ms - s_last_join_attempt > 1500) {
                        s_last_join_attempt = now_ms;
                        guest_try_join = true;
                        join_guest_slot = c.guest_slot;
                        join_host_id = c.ipc_state->host_steam_id;
                        join_secret = c.ipc_state->host_secret;
                        join_port = c.ipc_state->host_loopback_port;
                        std::memcpy(join_token.data(), c.ipc_state->host_loopback_token, 16);
                    }
                }
            }

            static bool s_guest_was_ready = false;
            if (ready && !s_guest_was_ready) {
                s_guest_was_ready = true;
                c.pending_preset_update.store(true, std::memory_order_relaxed);
                c.pending_fps_update.store(true, std::memory_order_relaxed);
            }
            if (c.pending_preset_update.load(std::memory_order_relaxed) || c.preset_apply_pending) {
                if (apply_profile_container_settings(true)) {
                    c.pending_preset_update.store(false, std::memory_order_relaxed);
                    c.preset_apply_pending = false;
                }
            }
            if (c.fps_reapply_ticks > 0) {
                --c.fps_reapply_ticks;
                const std::string want_fps = c.target_framerate.empty() ? std::string("60 FPS") : c.target_framerate;
                const std::uint32_t fps_int = parse_clamped_target_fps_int(want_fps);
                const char* sim_key = sim_tier_key_for_fps(fps_int);
                bool touched_tier = false;
                if (c.fps_reapply_ticks == 2u) {
                    if (read_tier_user_setting("Target Simulation") != sim_key) {
                        touched_tier |= apply_tier_user_setting("Target Simulation", sim_key);
                    }
                    if (read_tier_user_setting("Target Framerate") != "target_uncapped_present_tltr") {
                        touched_tier |= apply_tier_user_setting("Target Framerate", "target_uncapped_present_tltr");
                    }
                }
                const auto cur_freq = named_setting_value("ThreeLaneTimeRegulator.DefaultRenderFrequency");
                if (!cur_freq.has_value() || !float_setting_near(*cur_freq, 300.0f)) {
                    (void)change_named_setting("ThreeLaneTimeRegulator.DefaultRenderFrequency", "300.0", false);
                }
                if (touched_tier || c.fps_reapply_ticks == 0) {
                    request_scaling_reapply();
                }
            }
            if (c.pending_fps_update.exchange(false)) {
                const auto res = change_named_setting("PerfOverlay.DrawFps", c.show_fps ? "1" : "0", false);
                if (res.starts_with("error: Native settings require the game update thread")) {
                    c.pending_fps_update.store(true, std::memory_order_relaxed);
                }
            }

            if (!c.windows_tiled || (c.tick_count % 60 == 0)) {
                if (const HWND my_wnd = find_current_process_window()) {
                    const auto monitors = enumerate_monitors();
                    if (!monitors.empty()) {
                        bool active_slots[4]{true, false, false, false};
                        if (c.ipc_state) {
                            for (std::size_t s = 0; s < 4; ++s) active_slots[s] = c.ipc_state->active_slots[s];
                        }
                        if (c.guest_slot < 4u) active_slots[c.guest_slot] = true;
                        const auto vps = compute_assigned_viewports_win32(
                            monitors, active_slots, c.player_monitors.data(), c.layout, c.monitor_layouts.data());
                        if (const auto* my_vp = find_viewport_for_slot(vps, c.guest_slot)) {
                            const RECT target_r{my_vp->global_rect.left, my_vp->global_rect.top,
                                                my_vp->global_rect.right, my_vp->global_rect.bottom};
                            const int target_w = target_r.right - target_r.left;
                            const int target_h = target_r.bottom - target_r.top;
                            if (ready && target_w > 0 && target_h > 0 &&
                                (target_w != c.last_applied_guest_w || target_h != c.last_applied_guest_h)) {
                                guest_apply_res = true;
                                guest_res_w = target_w;
                                guest_res_h = target_h;
                            }
                            RECT cur{};
                            GetWindowRect(my_wnd, &cur);
                            const bool style_dirty = (GetWindowLongPtrW(my_wnd, GWL_STYLE) & WS_CAPTION) != 0 ||
                                                     (GetWindowLongPtrW(my_wnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
                            if (!c.windows_tiled || style_dirty ||
                                std::abs(cur.left - target_r.left) > 4 ||
                                std::abs(cur.top - target_r.top) > 4 ||
                                std::abs((cur.right - cur.left) - target_w) > 4 ||
                                std::abs((cur.bottom - cur.top) - target_h) > 4) {
                                guest_retile_wnd = my_wnd;
                                guest_retile_dirty_style = style_dirty || !c.windows_tiled;
                                guest_target_r = target_r;
                                c.windows_tiled = true;
                                sync_atomics(c);
                            }
                        }
                    }
                }
            }
        } else {
            if (c.pending_preset_update.load(std::memory_order_relaxed) || c.preset_apply_pending) {
                if (is_splitscreen_active_ctx(c)) {
                    if (apply_profile_container_settings(true)) {
                        c.pending_preset_update.store(false, std::memory_order_relaxed);
                        c.preset_apply_pending = false;
                        if (c.windows_tiled || is_any_guest_spawning(c) || active_guest_count(c) > 0) {
                            do_tile_windows = true;
                        }
                    }
                } else if (c.graphics_overridden) {
                    if (apply_profile_container_settings(false)) {
                        c.pending_preset_update.store(false, std::memory_order_relaxed);
                        c.preset_apply_pending = false;
                    }
                } else {
                    c.pending_preset_update.store(false, std::memory_order_relaxed);
                    c.preset_apply_pending = false;
                }
            }
            if (c.fps_reapply_ticks > 0) {
                if (!is_splitscreen_active_ctx(c) && !c.graphics_overridden) {
                    c.fps_reapply_ticks = 0;
                } else {
                    --c.fps_reapply_ticks;
                    const bool ss_active = is_splitscreen_active_ctx(c);
                    const std::string want_fps = ss_active
                        ? (c.target_framerate.empty() ? std::string("60 FPS") : c.target_framerate)
                        : (c.saved_sp_target_framerate.empty() ? std::string("60 FPS") : c.saved_sp_target_framerate);
                    const std::uint32_t fps_int = parse_clamped_target_fps_int(want_fps);
                    const char* sim_key = sim_tier_key_for_fps(fps_int);
                    const char* tf_key = ss_active ? "target_uncapped_present_tltr" : fps_to_tier_key(want_fps);
                    const char* expected_freq = ss_active
                        ? "300.0"
                        : ((fps_int < 45u) ? "30.0" : ((fps_int <= 60u) ? "60.0" : "300.0"));
                    const float expected_hz = ss_active
                        ? 300.0f
                        : ((fps_int < 45u) ? 30.0f : ((fps_int <= 60u) ? 60.0f : 300.0f));
                    bool touched_tier = false;
                    if (c.fps_reapply_ticks == 2u) {
                        if (read_tier_user_setting("Target Simulation") != sim_key) {
                            touched_tier |= apply_tier_user_setting("Target Simulation", sim_key);
                        }
                        if (read_tier_user_setting("Target Framerate") != tf_key) {
                            touched_tier |= apply_tier_user_setting("Target Framerate", tf_key);
                        }
                    }
                    const auto cur_freq = named_setting_value("ThreeLaneTimeRegulator.DefaultRenderFrequency");
                    if (!cur_freq.has_value() || !float_setting_near(*cur_freq, expected_hz)) {
                        (void)change_named_setting("ThreeLaneTimeRegulator.DefaultRenderFrequency", expected_freq, false);
                    }
                    if (touched_tier || c.fps_reapply_ticks == 0) {
                        request_scaling_reapply();
                    }
                }
            }
            if (c.pending_fps_update.exchange(false)) {
                if (is_splitscreen_active_ctx(c) || c.graphics_overridden) {
                    const auto res = change_named_setting("PerfOverlay.DrawFps", c.show_fps ? "1" : "0", false);
                    if (res.starts_with("error: Native settings require the game update thread")) {
                        c.pending_fps_update.store(true, std::memory_order_relaxed);
                    }
                }
            }
            if (is_splitscreen_active_ctx(c) && c.splitscreen_profile_active && (c.tick_count % 60 == 0)) {
                try {
                    const auto ss_path = splitscreen_profile_container_path();
                    if (!ss_path.empty()) {
                        std::error_code ec;
                        const auto data_file = ss_path / L"DATA";
                        if (std::filesystem::exists(data_file, ec)) {
                            const auto wt = std::filesystem::last_write_time(data_file, ec);
                            if (!ec && c.last_ss_profile_write_time != std::filesystem::file_time_type{} &&
                                wt != c.last_ss_profile_write_time) {
                                c.last_ss_profile_write_time = wt;
                                const auto reloaded = get_splitscreen_graphics_state(true);
                                c.graphics_preset = reloaded.preset;
                                c.target_framerate = reloaded.target_framerate;
                                c.options_str = reloaded.options_str;
                                c.monitor_hdr = reloaded.monitor_hdr;
                                if (c.ipc_state) {
                                    strncpy_s(c.ipc_state->graphics_preset, c.graphics_preset.c_str(), sizeof(c.ipc_state->graphics_preset) - 1);
                                    strncpy_s(c.ipc_state->target_framerate, c.target_framerate.c_str(), sizeof(c.ipc_state->target_framerate) - 1);
                                    strncpy_s(c.ipc_state->options_str, c.options_str.c_str(), sizeof(c.ipc_state->options_str) - 1);
                                    for (std::size_t m = 0; m < kMaxMonitors; ++m) c.ipc_state->monitor_hdr[m] = c.monitor_hdr[m];
                                    ++c.ipc_state->sequence;
                                }
                                c.pending_preset_update.store(true, std::memory_order_relaxed);
                            } else if (!ec && c.last_ss_profile_write_time == std::filesystem::file_time_type{}) {
                                c.last_ss_profile_write_time = wt;
                            }
                        }
                    }
                } catch (...) {}
            }
            if (c.pending_restore_host.exchange(false)) do_restore_host = true;
            if (c.pending_tile_windows.exchange(false)) do_tile_windows = true;
            if (c.ipc_state) {
                const std::uint32_t cur_grab_seq = c.ipc_state->grab_sequence;
                if (cur_grab_seq != c.last_seen_grab_sequence) {
                    c.last_seen_grab_sequence = cur_grab_seq;
                    if (c.ipc_state->grab_playlist_id != 0) {
                        apply_music_grab_on_host(c.ipc_state->grab_playlist_id);
                    }
                }
                for (std::uint32_t slot = 1u; slot <= 3u; ++slot) {
                    if (c.ipc_state->peer_dropout_requested[slot] != 0u) {
                        c.ipc_state->peer_dropout_requested[slot] = 0u;
                        const auto& g = c.guests[slot - 1u];
                        if (g.process || g.is_spawning.load(std::memory_order_relaxed)) {
                            requested_dropout_slots.push_back(slot);
                        }
                    }
                }
            }
            update_identify_windows(c);
            for (HWND banner : c.banner_windows) {
                if (banner && IsWindow(banner)) {
                    MSG msg;
                    while (PeekMessageW(&msg, banner, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                }
            }

            bool any_child_terminated = false;
            for (std::size_t i = 0; i < 3; ++i) {
                if (const HANDLE proc = raw_handle(c.guests[i].process)) {
                    DWORD exit_code = 0;
                    if (GetExitCodeProcess(proc, &exit_code) && exit_code != STILL_ACTIVE) {
                        ++c.guests[i].spawn_generation;
                        c.guests[i].process.reset();
                        c.guests[i].thread.reset();
                        c.guests[i].pid = 0;
                        c.guests[i].window = nullptr;
                        c.guests[i].is_spawning.store(false, std::memory_order_relaxed);
                        c.guests[i].initial_teleported = false;
                        any_child_terminated = true;
                    }
                }
            }
            if (any_child_terminated) {
                c.join_prompt.reset();
                if (c.ipc_state) {
                    c.ipc_state->player_count = static_cast<std::uint32_t>(total_active_players(c));
                    const auto mask = active_players_mask(c);
                    for (std::size_t s = 0; s < 4; ++s) {
                        c.ipc_state->active_slots[s] = mask[s];
                        if (!mask[s]) {
                            c.ipc_state->pacer_peer_present_fps_x100[s] = 0;
                            c.ipc_state->pacer_peer_work_ms_x100[s] = 0;
                            c.ipc_state->pacer_peer_stamp_ms[s] = 0;
                            c.ipc_state->peer_in_world[s] = 0;
                            c.ipc_state->peer_dropout_requested[s] = 0;
                        }
                    }
                    ++c.ipc_state->sequence;
                }
                update_audio_routing(c, true);
                if (active_guest_count(c) == 0 && !is_any_guest_spawning(c)) {
                    c.windows_tiled = false;
                    do_restore_host = true;
                } else {
                    do_tile_windows = true;
                }
                sync_atomics(c);
            }

            if ((c.tick_count % 15 == 0) && ready && multiplayer_session_active()) {
                const auto m = multiplayer::model();
                for (std::size_t i = 0; i < 3; ++i) {
                    const std::uint32_t slot = static_cast<std::uint32_t>(i + 1);
                    const bool peer_in_world = c.ipc_state && c.ipc_state->peer_in_world[slot] != 0;
                    const std::uint64_t expected_id = offline_steam::guest_steam_id(slot);
                    bool slot_connected = false;
                    std::size_t connected_guests = 0;
                    for (const auto& player : m.roster) {
                        if (player.id != m.local_id && player.connected) {
                            ++connected_guests;
                            if (player.id == expected_id) slot_connected = true;
                        }
                    }
                    if (!slot_connected && connected_guests >= slot) slot_connected = true;
                    if (is_guest_slot_ready_for_initial_teleport(
                            c.guests[i].process != nullptr,
                            c.guests[i].initial_teleported,
                            peer_in_world,
                            slot_connected)) {
                        teleport_slots.push_back(slot);
                    }
                }
            }

            if (!do_restore_host && c.windows_tiled && is_splitscreen_active_ctx(c) && (c.tick_count % 60 == 0)) {
                do_check_z_order = true;
                const auto monitors = enumerate_monitors();
                if (!monitors.empty()) {
                    bool active_slots[4]{true, false, false, false};
                    for (std::size_t i = 0; i < 3; ++i) {
                        active_slots[i + 1] = (c.guests[i].process != nullptr ||
                                               c.guests[i].is_spawning.load(std::memory_order_relaxed));
                    }
                    const auto vps = compute_assigned_viewports_win32(
                        monitors, active_slots, c.player_monitors.data(), c.layout, c.monitor_layouts.data());
                    if (const auto* vp0 = find_viewport_for_slot(vps, 0); vp0 && c.host_window && IsWindow(c.host_window)) {
                        const RECT exp{vp0->global_rect.left, vp0->global_rect.top, vp0->global_rect.right, vp0->global_rect.bottom};
                        RECT cur{};
                        GetWindowRect(c.host_window, &cur);
                        const bool dirty = (GetWindowLongPtrW(c.host_window, GWL_STYLE) & WS_CAPTION) != 0 ||
                                           (GetWindowLongPtrW(c.host_window, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
                        if (dirty || std::abs(cur.left - exp.left) > 4 || std::abs(cur.top - exp.top) > 4 ||
                            std::abs((cur.right - cur.left) - (exp.right - exp.left)) > 4 ||
                            std::abs((cur.bottom - cur.top) - (exp.bottom - exp.top)) > 4) {
                            snap_host_wnd = c.host_window;
                            snap_host_dirty_style = dirty;
                            snap_host_rect = exp;
                        }
                    }
                    for (std::size_t i = 0; i < 3; ++i) {
                        const std::uint32_t slot = static_cast<std::uint32_t>(i + 1);
                        if (!active_slots[slot]) continue;
                        const auto* vpk = find_viewport_for_slot(vps, slot);
                        const HWND gw = c.guests[i].window;
                        if (vpk && gw && IsWindow(gw)) {
                            const RECT exp{vpk->global_rect.left, vpk->global_rect.top, vpk->global_rect.right, vpk->global_rect.bottom};
                            RECT cur{};
                            GetWindowRect(gw, &cur);
                            const bool dirty = (GetWindowLongPtrW(gw, GWL_STYLE) & WS_CAPTION) != 0 ||
                                               (GetWindowLongPtrW(gw, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
                            if (dirty || std::abs(cur.left - exp.left) > 4 || std::abs(cur.top - exp.top) > 4 ||
                                std::abs((cur.right - cur.left) - (exp.right - exp.left)) > 4 ||
                                std::abs((cur.bottom - cur.top) - (exp.bottom - exp.top)) > 4) {
                                snap_items.push_back({gw, dirty, exp});
                            }
                        }
                    }
                }
            }

            const bool any_active_disconnected = !c.controller_mgr.all_active_players_connected(active_players_mask(c));
            const std::size_t cur_active_guests = active_guest_count(c);
            if (any_active_disconnected || cur_active_guests >= 3) {
                c.join_prompt.reset();
            } else if (should_poll_start_to_join(c.enabled, ready, cur_active_guests, any_active_disconnected)) {
                const auto xinput_fn = get_xinput_fn();
                const std::uint32_t avail_slot = find_first_available_guest_slot(c);
                if (xinput_fn && avail_slot != 0) {
                    const auto now_ms = current_time_ms();
                    (void)c.join_prompt.check_timeout(now_ms);
                    const bool online_blocked = is_online_session_blocking_splitscreen();
                    const bool singleplayer_ok = !online_blocked && is_singleplayer_freeskate();
                    for (std::uint32_t pad = 0; pad < 4; ++pad) {
                        if (is_pad_assigned_to_active_player(c, pad)) continue;
                        XINPUT_STATE state{};
                        DWORD res = ERROR_DEVICE_NOT_CONNECTED;
                        { overlay::detail::OverlayInputAccess access; res = xinput_fn(pad, &state); }
                        const bool connected = (res == ERROR_SUCCESS);
                        const auto evt = c.join_prompt.update_slot(
                            pad, connected, connected ? state.Gamepad.wButtons : std::uint16_t{0},
                            now_ms, singleplayer_ok, avail_slot);
                        if (evt == JoinPromptEvent::blocked_by_guard) {
                            overlay::notify(overlay::NoticeLevel::warning, "Splitscreen",
                                online_blocked ? std::string(kOnlineBlocksSplitscreenToast)
                                               : "Splitscreen can only be initiated in singleplayer freeskate.");
                        } else if (evt == JoinPromptEvent::prompt_arm) {
                            overlay::notify(overlay::NoticeLevel::info, "Splitscreen",
                                std::format("Player {}: press START again to join", avail_slot + 1));
                        } else if (evt == JoinPromptEvent::confirmed) {
                            spawn_target_slot = c.join_prompt.target_guest_slot();
                            spawn_target_pad = pad;
                            c.join_prompt.complete_spawn_dispatch();
                            break;
                        }
                    }
                }
            }
        }

        update_audio_routing(c);

        scaling_is_guest = c.is_guest;
        scaling_active_players = static_cast<std::uint32_t>(total_active_players(c));

        if (is_splitscreen_active_ctx(c) && c.ipc_state) {
            eq_ipc = c.ipc_state;
            eq_slot = c.is_guest ? c.guest_slot : 0u;
            eq_active_slots = active_players_mask(c);
            eq_target_fps = c.target_framerate;
        }

        if (c.verbose_logging) {
            perf_snap.is_guest = c.is_guest;
            perf_snap.guest_slot = c.guest_slot;
            perf_snap.active_players = scaling_active_players;
            perf_snap.base = c.base;
            perf_snap.hwnd = c.is_guest
                ? find_current_process_window()
                : (c.host_window ? c.host_window : find_current_process_window());
            perf_snap.graphics_preset = c.graphics_preset;
            perf_snap.target_framerate = c.target_framerate;
            do_perf_tick = true;
        }
    }

    if (guest_try_join) {
        const auto res = multiplayer::join_local_loopback(
            offline_steam::guest_steam_id(join_guest_slot),
            join_host_id, join_secret, join_port, join_token);
        log_verbose("[Splitscreen] [Guest] join_local_loopback(port={}) -> {}", join_port, res);
    }

    for (const std::uint32_t slot : requested_dropout_slots) {
        despawn_guest(slot);
        auto& c = ctx();
        if (c.pending_restore_host.exchange(false)) do_restore_host = true;
        if (c.pending_tile_windows.exchange(false)) do_tile_windows = true;
    }

    for (const std::uint32_t slot : teleport_slots) {
        if (detail::try_teleport_guest_to_p1(slot)) {
            auto& c = ctx();
            std::lock_guard lock(c.mutex);
            if (slot >= 1 && slot <= 3) c.guests[slot - 1].initial_teleported = true;
        }
    }

    if (guest_retile_wnd) {
        if (guest_retile_dirty_style) make_borderless(guest_retile_wnd);
        SetWindowPos(guest_retile_wnd, HWND_TOPMOST,
            guest_target_r.left, guest_target_r.top,
            guest_target_r.right - guest_target_r.left,
            guest_target_r.bottom - guest_target_r.top,
            (guest_retile_dirty_style ? SWP_FRAMECHANGED : 0) | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    if (guest_apply_res) {
        if (lua_startup::apply_runtime_display_resolution(
                static_cast<unsigned>(guest_res_w), static_cast<unsigned>(guest_res_h))) {
            auto& c = ctx();
            std::lock_guard lock(c.mutex);
            c.last_applied_guest_w = guest_res_w;
            c.last_applied_guest_h = guest_res_h;
            c.windows_tiled = false;
        }
        request_scaling_reapply();
    }

    if (do_restore_host) {
        auto& c = ctx();
        bool stop_loopback_now = false;
        bool stop_focus_now = false;
        {
            std::lock_guard lock(c.mutex);
            if (active_guest_count(c) == 0 && !is_any_guest_spawning(c) && !c.is_guest) {
                const bool was_loopback = c.loopback_host_active ||
                                          (c.ipc_state && c.ipc_state->host_session_active);
                c.loopback_host_active = false;
                if (c.ipc_state) {
                    c.ipc_state->host_session_active = false;
                    c.ipc_state->host_steam_id = 0;
                    c.ipc_state->host_secret = 0;
                    c.ipc_state->host_loopback_port = 0;
                    std::memset(c.ipc_state->host_loopback_token, 0, sizeof(c.ipc_state->host_loopback_token));
                    c.ipc_state->map_switch_active = false;
                    c.ipc_state->map_switch_active_slot = -1;
                    c.ipc_state->map_switch_world = 0;
                    std::memset(c.ipc_state->map_switch_label, 0, sizeof(c.ipc_state->map_switch_label));
                    ++c.ipc_state->sequence;
                }
                stop_loopback_now = was_loopback && multiplayer::is_local_loopback_session();
                stop_focus_now = true;
            }
        }
        if (stop_loopback_now) (void)multiplayer::command("stop");
        set_splitscreen_profile_active(false);
        (void)change_named_setting("PerfOverlay.DrawFps", "0", false);
        restore_cpu();
        destroy_loading_banner(c);
        restore_host_window(c);
        restore_graphics_overrides(c);
        reset_audio_routing();
        reset_pacer_trackers();
        perf_emit_summary("session_stop", false);
        if (stop_focus_now) stop_protoinput_focus_loop();
    }
    if (do_tile_windows) tile_windows_edge_to_edge(ctx());
    if (snap_host_wnd) {
        if (snap_host_dirty_style) make_borderless(snap_host_wnd);
        SetWindowPos(snap_host_wnd, HWND_TOPMOST, snap_host_rect.left, snap_host_rect.top,
            snap_host_rect.right - snap_host_rect.left, snap_host_rect.bottom - snap_host_rect.top,
            (snap_host_dirty_style ? SWP_FRAMECHANGED : 0) | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    for (const auto& item : snap_items) {
        if (item.wnd && IsWindow(item.wnd)) {
            if (item.dirty_style) make_borderless(item.wnd);
            SetWindowPos(item.wnd, HWND_TOPMOST, item.rect.left, item.rect.top,
                item.rect.right - item.rect.left, item.rect.bottom - item.rect.top,
                (item.dirty_style ? SWP_FRAMECHANGED : 0) | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
        }
    }
    if (do_check_z_order) ensure_splitscreen_z_order(ctx());
    if (spawn_target_slot != 0) spawn_guest(spawn_target_slot, spawn_target_pad);
    log_tick_rate();

    if (eq_ipc) {
        pacer_update_equalization_ipc(eq_ipc, eq_slot, eq_active_slots, ready, eq_target_fps);
    }
    if (do_check_stuck_loading_screen && loading_screen::dismiss_if_visible(base, client)) {
        logging::write(logging::Level::info, logging::Channel::runtime,
            "[Splitscreen] Dismissed stuck loading screen after skater spawn.");
    }
    scaling_tick(scaling_is_guest, scaling_active_players, ready && skater_live);
    if (verbose_changed) {
        perf_on_verbose_toggled(new_verbose_val);
    }
    if (do_perf_tick) {
        perf_tick(perf_snap);
    } else if (!g_verbose_logging.load(std::memory_order_relaxed)) {
        perf_on_verbose_toggled(false);
    }
}

namespace {
std::atomic<bool> s_guest_rumble{true};
}

bool is_guest_rumble() noexcept { return s_guest_rumble.load(std::memory_order_relaxed); }
void set_guest_rumble(bool rumble) noexcept { s_guest_rumble.store(rumble, std::memory_order_relaxed); }

} // namespace dingosdk::splitscreen
