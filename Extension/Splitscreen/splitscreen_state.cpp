#include "splitscreen_internal.h"
#include "splitscreen_model.h"
#include "splitscreen_pacer_model.h"
#include "splitscreen_service.h"
#include "Extension/World/loading_screen.h"
#include "Engine/Core/Log/logging.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <Windows.h>

#ifndef PROCESS_POWER_THROTTLING_CURRENT_VERSION
#define PROCESS_POWER_THROTTLING_CURRENT_VERSION 1
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

namespace dingosdk::splitscreen {
namespace detail {

std::atomic<PFN_XInputSetState> original_xinput_set_state{nullptr};
std::atomic<PFN_GetForegroundWindow> original_get_foreground_window{nullptr};
std::atomic<PFN_GetActiveWindow> original_get_active_window{nullptr};
std::atomic<PFN_GetFocus> original_get_focus{nullptr};
std::atomic<PFN_IsIconic> original_is_iconic{nullptr};

// Lock-free atomics for high-frequency engine hooks (default off so single-player is untouched).
std::atomic<bool> g_unfocused_render_enabled{false};
std::atomic<bool> g_pad_active{false};
std::atomic<bool> g_is_guest{false};
std::atomic<std::uint32_t> g_guest_slot{0};
std::atomic<bool> g_verbose_logging{false};
std::atomic<std::uint32_t> g_p1_pad{0};
std::atomic<std::uint32_t> g_guest_pad{1};
std::atomic<HWND> g_host_window{nullptr};
std::atomic<bool> g_splitscreen_active{false};
std::atomic<bool> g_splitscreen_enabled{false};
std::atomic<std::uint32_t> g_active_guest_count{0};
std::atomic<AudioMode> g_audio_mode{AudioMode::full_both};
std::atomic<bool> g_shared_monitor_tile{false};
std::atomic<bool> g_show_fps{false};
std::atomic<std::uint32_t> g_pacer_target_fps_x100{6000u};
std::atomic<std::uint32_t> g_pacer_effective_fps_x100{6000u};
std::atomic<std::uint32_t> g_pacer_slot_ordinal{0u};
std::atomic<std::uint32_t> g_pacer_active_players{1u};
std::atomic<std::int64_t> g_pacer_epoch_qpc{0};

ServiceContext& ctx() noexcept {
    static ServiceContext instance;
    return instance;
}

void sync_atomics(const ServiceContext& c) noexcept {
    const bool is_ss = is_splitscreen_active_ctx(c);
    // Keep solo 1P untouched even when enabled (START-to-join polling only).
    const bool unfocused = c.is_guest || is_ss;
    g_splitscreen_enabled.store(c.enabled, std::memory_order_relaxed);
    g_unfocused_render_enabled.store(unfocused, std::memory_order_relaxed);
    g_pad_active.store(unfocused, std::memory_order_relaxed);
    g_is_guest.store(c.is_guest, std::memory_order_relaxed);
    g_guest_slot.store(c.guest_slot, std::memory_order_relaxed);
    g_verbose_logging.store(c.verbose_logging, std::memory_order_relaxed);
    g_p1_pad.store(c.controller_mgr.get_player_pad(0), std::memory_order_relaxed);
    g_guest_pad.store(
        c.is_guest ? c.guest_pad_slot : c.controller_mgr.get_player_pad(1),
        std::memory_order_relaxed);
    g_host_window.store(c.host_window, std::memory_order_relaxed);
    g_splitscreen_active.store(is_ss, std::memory_order_relaxed);
    g_active_guest_count.store(static_cast<std::uint32_t>(active_guest_count(c)), std::memory_order_relaxed);
    g_audio_mode.store(c.audio_mode, std::memory_order_relaxed);

    const double target_fps = parse_pacer_target_fps(c.target_framerate);
    const std::uint32_t target_x100 = (target_fps > 0.0)
        ? static_cast<std::uint32_t>(target_fps * 100.0 + 0.5)
        : 0u;
    g_pacer_target_fps_x100.store(target_x100, std::memory_order_relaxed);
    if (!is_ss) {
        g_pacer_effective_fps_x100.store(target_x100, std::memory_order_relaxed);
    }

    const auto pacer_assign = compute_pacer_slot_assignment(
        active_players_mask(c), c.is_guest ? c.guest_slot : 0u);
    g_pacer_slot_ordinal.store(pacer_assign.slot_ordinal, std::memory_order_relaxed);
    g_pacer_active_players.store(pacer_assign.active_players, std::memory_order_relaxed);
    if (c.ipc_state && c.ipc_state->pacer_epoch_qpc != 0) {
        g_pacer_epoch_qpc.store(c.ipc_state->pacer_epoch_qpc, std::memory_order_relaxed);
    }

    bool shared_tile = false;
    if (is_ss) {
        const auto mask = active_players_mask(c);
        const std::uint32_t my_slot = c.is_guest ? ((c.guest_slot < 4u) ? c.guest_slot : 1u) : 0u;
        const std::array<std::uint32_t, 4> mons = (c.is_guest && c.ipc_state)
            ? std::array<std::uint32_t, 4>{
                c.ipc_state->player_monitors[0],
                c.ipc_state->player_monitors[1],
                c.ipc_state->player_monitors[2],
                c.ipc_state->player_monitors[3]}
            : c.player_monitors;
        const Layout eff_layout = (c.is_guest && c.ipc_state) ? c.ipc_state->layout : c.layout;
        if (eff_layout != Layout::multi_monitor) {
            std::uint32_t active_cnt = 0u;
            for (bool active : mask) {
                if (active) ++active_cnt;
            }
            shared_tile = (active_cnt > 1u);
        } else {
            std::uint32_t same_mon_cnt = 0u;
            for (std::uint32_t s = 0u; s < 4u; ++s) {
                if ((mask[s] || s == my_slot) && mons[s] == mons[my_slot]) {
                    ++same_mon_cnt;
                }
            }
            shared_tile = (same_mon_cnt > 1u);
        }
    }
    g_shared_monitor_tile.store(shared_tile, std::memory_order_relaxed);
}

void ensure_host_resources_locked(ServiceContext& c) noexcept {
    if (c.is_guest || c.host_resources_ready) return;

    c.job_object = create_child_job_object();

    // Disable Windows EcoQoS / Power Throttling while splitscreen is active so Host keeps
    // foreground-equivalent scheduling alongside guest windows.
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

    // Reset ReSkate_Guest.log once per Host splitscreen activation so guest logs stay bounded.
    try {
        const auto log_status = logging::status();
        if (!log_status.directory.empty()) {
            const auto guest_log = log_status.directory / L"ReSkate_Guest.log";
            const HANDLE reset = CreateFileW(
                guest_log.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (reset != INVALID_HANDLE_VALUE) {
                CloseHandle(reset);
            }
        }
    } catch (...) {}

    c.host_monitor_index = static_cast<std::uint32_t>(get_window_monitor_index(c.host_window));
    c.player_monitors[0] = c.host_monitor_index;

    c.ipc_file = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SplitscreenIPCState), L"Local\\ReSkateSplitscreenIPC");
    if (c.ipc_file) {
        c.ipc_state = reinterpret_cast<SplitscreenIPCState*>(
            MapViewOfFile(c.ipc_file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SplitscreenIPCState)));
        if (c.ipc_state) {
            std::memset(c.ipc_state, 0, sizeof(SplitscreenIPCState));
            c.ipc_state->magic = kIpcMagic;
            c.ipc_state->version = kIpcVersion;
            c.ipc_state->sequence = 1;
            c.ipc_state->layout = c.layout;
            c.ipc_state->audio_mode = c.audio_mode;
            c.ipc_state->audio_inverted = c.audio_inverted;
            c.ipc_state->master_volume = 1.0f;
            c.ipc_state->verbose_logging = c.verbose_logging;
            c.ipc_state->player_count = 1;
            c.ipc_state->host_monitor_index = c.host_monitor_index;
            c.ipc_state->show_fps = c.show_fps;
            c.ipc_state->splitscreen_profile_active = c.splitscreen_profile_active;
            LARGE_INTEGER pacer_epoch{};
            QueryPerformanceCounter(&pacer_epoch);
            c.ipc_state->pacer_epoch_qpc = pacer_epoch.QuadPart;
            g_pacer_epoch_qpc.store(pacer_epoch.QuadPart, std::memory_order_relaxed);
            strncpy_s(c.ipc_state->graphics_preset, c.graphics_preset.c_str(), sizeof(c.ipc_state->graphics_preset) - 1);
            strncpy_s(c.ipc_state->target_framerate, c.target_framerate.c_str(), sizeof(c.ipc_state->target_framerate) - 1);
            strncpy_s(c.ipc_state->options_str, c.options_str.c_str(), sizeof(c.ipc_state->options_str) - 1);
            for (std::size_t m = 0; m < kMaxMonitors; ++m) {
                c.ipc_state->monitor_hdr[m] = c.monitor_hdr[m];
            }
            for (std::size_t i = 0; i < 4; ++i) {
                c.ipc_state->player_monitors[i] = c.player_monitors[i];
                c.ipc_state->active_slots[i] = (i == 0);
                c.ipc_state->player_pads[i] = c.controller_mgr.get_player_pad(static_cast<std::uint32_t>(i));
                c.ipc_state->player_pad_connected[i] = c.controller_mgr.is_player_connected(static_cast<std::uint32_t>(i));
            }
            for (std::size_t m = 0; m < kMaxMonitors; ++m) {
                c.ipc_state->monitor_layouts[m] = c.monitor_layouts[m];
            }
        }
    }

    install_focus_hooks();
    loading_screen::ensure_world_partition_hook(c.base);
    start_protoinput_focus_loop();
    c.host_resources_ready = true;
}

} // namespace detail

using namespace detail;

bool is_enabled() noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    return c.enabled;
}

void set_enabled(bool enabled) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    c.enabled = enabled;
    if (!enabled) {
        c.join_prompt.reset();
    }
    sync_atomics(c);
}

bool is_verbose_logging() noexcept {
    return g_verbose_logging.load(std::memory_order_relaxed);
}

void set_verbose_logging(bool enabled) noexcept {
    {
        auto& c = ctx();
        std::lock_guard lock(c.mutex);
        c.verbose_logging = enabled;
        g_verbose_logging.store(enabled, std::memory_order_relaxed);
        if (c.ipc_state) {
            c.ipc_state->verbose_logging = enabled;
            ++c.ipc_state->sequence;
        }
    }
    perf_on_verbose_toggled(enabled);
}

std::uint32_t get_player_monitor(std::uint32_t player_slot) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (player_slot >= 4) return 0;
    return c.player_monitors[player_slot];
}

void set_player_monitor(std::uint32_t player_slot, std::uint32_t monitor_idx) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (player_slot >= 4) return;
    const auto count = static_cast<std::uint32_t>(enumerate_monitors().size());
    if (count > 0 && monitor_idx >= count) monitor_idx = count - 1;
    c.player_monitors[player_slot] = monitor_idx;
    if (player_slot == 0) c.host_monitor_index = monitor_idx;
    if (c.ipc_state) {
        c.ipc_state->player_monitors[player_slot] = monitor_idx;
        if (player_slot == 0) c.ipc_state->host_monitor_index = monitor_idx;
        ++c.ipc_state->sequence;
    }
    if (is_splitscreen_active_ctx(c)) {
        c.pending_tile_windows.store(true, std::memory_order_relaxed);
    }
    sync_atomics(c);
}

Layout get_layout() noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    return c.layout;
}

void set_layout(Layout layout) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    c.layout = layout;
    if (c.ipc_state) {
        c.ipc_state->layout = layout;
        ++c.ipc_state->sequence;
    }
    if (is_splitscreen_active_ctx(c)) {
        c.pending_tile_windows.store(true, std::memory_order_relaxed);
    }
    sync_atomics(c);
}

Layout get_monitor_layout(std::size_t monitor_index) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    return (monitor_index < kMaxMonitors) ? c.monitor_layouts[monitor_index] : Layout::horizontal;
}

void set_monitor_layout(std::size_t monitor_index, Layout layout) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (monitor_index >= kMaxMonitors) return;
    c.monitor_layouts[monitor_index] = layout;
    if (c.ipc_state) {
        c.ipc_state->monitor_layouts[monitor_index] = layout;
        ++c.ipc_state->sequence;
    }
    if (is_splitscreen_active_ctx(c)) {
        c.pending_tile_windows.store(true, std::memory_order_relaxed);
    }
}

std::size_t monitor_count() noexcept {
    return enumerate_monitors().size();
}

AudioMode get_audio_mode() noexcept {
    return g_audio_mode.load(std::memory_order_relaxed);
}

void set_audio_mode(AudioMode mode) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    c.audio_mode = mode;
    g_audio_mode.store(mode, std::memory_order_relaxed);
    if (c.ipc_state) {
        c.ipc_state->audio_mode = mode;
        ++c.ipc_state->sequence;
    }
    if (is_splitscreen_active_ctx(c)) {
        update_audio_routing(c, true);
    }
}

bool is_guest() noexcept {
    return g_is_guest.load(std::memory_order_relaxed);
}

std::uint32_t guest_slot() noexcept {
    return g_guest_slot.load(std::memory_order_relaxed);
}

bool is_splitscreen_active() noexcept {
    return g_splitscreen_active.load(std::memory_order_relaxed);
}

bool is_unfocused_render_enabled() noexcept {
    return g_unfocused_render_enabled.load(std::memory_order_relaxed);
}

bool is_pad_active() noexcept {
    return g_pad_active.load(std::memory_order_relaxed);
}

bool is_shared_monitor_tile() noexcept {
    return g_shared_monitor_tile.load(std::memory_order_relaxed);
}

bool is_guest_spawned(std::uint32_t slot) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (c.is_guest) return true;
    if (slot < 1 || slot > 3) return false;
    const auto& g = c.guests[slot - 1];
    if (g.is_spawning.load(std::memory_order_relaxed)) return true;
    const HANDLE proc = raw_handle(g.process);
    if (!proc) return false;
    DWORD exit_code = 0;
    return GetExitCodeProcess(proc, &exit_code) && (exit_code == STILL_ACTIVE);
}

std::uint32_t active_guest_count() noexcept {
    return g_active_guest_count.load(std::memory_order_relaxed);
}

std::uint32_t active_player_count() noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    return static_cast<std::uint32_t>(total_active_players(c));
}

bool is_join_prompt_armed() noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    return c.join_prompt.is_armed();
}

void update_map_switch_state(bool active, std::int32_t active_slot, std::uint64_t world, std::string_view map_label) noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (c.is_guest || !c.ipc_state) return;
    c.ipc_state->map_switch_world = world;
    c.ipc_state->map_switch_active_slot = active_slot;
    std::memset(c.ipc_state->map_switch_label, 0, sizeof(c.ipc_state->map_switch_label));
    if (!map_label.empty()) {
        const std::size_t n = (std::min)(map_label.size(), sizeof(c.ipc_state->map_switch_label) - 1);
        std::memcpy(c.ipc_state->map_switch_label, map_label.data(), n);
    }
    c.ipc_state->map_switch_active = active;
}

MapSwitchStatus get_map_switch_status() noexcept {
    MapSwitchStatus out{};
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (!c.ipc_state || c.ipc_state->magic != kIpcMagic || c.ipc_state->version != kIpcVersion) return out;
    out.active = c.ipc_state->map_switch_active;
    out.active_slot = c.ipc_state->map_switch_active_slot;
    out.world = c.ipc_state->map_switch_world;
    if (c.ipc_state->map_switch_label[0] != '\0') {
        const std::size_t max_len = sizeof(c.ipc_state->map_switch_label) - 1;
        out.map_label.assign(c.ipc_state->map_switch_label,
            strnlen(c.ipc_state->map_switch_label, max_len));
    }
    return out;
}

void clear_host_session() noexcept {
    auto& c = ctx();
    std::lock_guard lock(c.mutex);
    if (c.is_guest) return;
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
}

} // namespace dingosdk::splitscreen
