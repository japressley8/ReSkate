#include "splitscreen_service.h"
#include "Engine/Core/Platform/splitscreen_paths.h"
#include <atomic>
#include <cstdint>

namespace dingosdk::splitscreen {
namespace {

std::atomic<bool> g_is_guest{false};
std::atomic<std::uint32_t> g_guest_slot{0};
std::atomic<bool> g_verbose_logging{false};
std::atomic<bool> g_guest_rumble{true};
std::atomic<Layout> g_layout{Layout::horizontal};
std::atomic<AudioMode> g_audio_mode{AudioMode::full_both};
std::atomic<bool> g_audio_inverted{false};

} // namespace

bool init(std::uintptr_t) noexcept {
    if (const auto slot = splitscreen_paths::current_guest_slot()) {
        g_is_guest.store(true, std::memory_order_relaxed);
        g_guest_slot.store(static_cast<std::uint32_t>(*slot), std::memory_order_relaxed);
    } else {
        g_is_guest.store(false, std::memory_order_relaxed);
        g_guest_slot.store(0u, std::memory_order_relaxed);
    }
    return true;
}

void tick(std::uintptr_t, std::uintptr_t, bool, bool) noexcept {}

bool is_enabled() noexcept { return false; }
void set_enabled(bool) noexcept {}
bool is_verbose_logging() noexcept { return g_verbose_logging.load(std::memory_order_relaxed); }
void set_verbose_logging(bool enabled) noexcept { g_verbose_logging.store(enabled, std::memory_order_relaxed); }

std::uint32_t get_player_monitor(std::uint32_t) noexcept { return 0u; }
void set_player_monitor(std::uint32_t, std::uint32_t) noexcept {}
Layout get_layout() noexcept { return g_layout.load(std::memory_order_relaxed); }
void set_layout(Layout layout) noexcept { g_layout.store(layout, std::memory_order_relaxed); }
Layout get_monitor_layout(std::size_t) noexcept { return Layout::horizontal; }
void set_monitor_layout(std::size_t, Layout) noexcept {}
std::size_t monitor_count() noexcept { return 1u; }
std::vector<MonitorInfo> get_monitors_info() noexcept { return {}; }
void identify_monitors() noexcept {}
std::uint32_t get_primary_monitor() noexcept { return 0u; }

AudioMode get_audio_mode() noexcept { return g_audio_mode.load(std::memory_order_relaxed); }
void set_audio_mode(AudioMode mode) noexcept { g_audio_mode.store(mode, std::memory_order_relaxed); }
bool is_audio_inverted() noexcept { return g_audio_inverted.load(std::memory_order_relaxed); }
void set_audio_inverted(bool inverted) noexcept { g_audio_inverted.store(inverted, std::memory_order_relaxed); }
void on_environmental_music_grabbed(std::uint32_t) noexcept {}

bool is_guest() noexcept { return g_is_guest.load(std::memory_order_relaxed); }
std::uint32_t guest_slot() noexcept { return g_guest_slot.load(std::memory_order_relaxed); }
bool is_splitscreen_active() noexcept { return g_is_guest.load(std::memory_order_relaxed); }

bool is_unfocused_render_enabled() noexcept { return g_is_guest.load(std::memory_order_relaxed); }
bool is_pad_active() noexcept { return g_is_guest.load(std::memory_order_relaxed); }
bool is_shared_monitor_tile() noexcept { return false; }
void install_focus_hooks() noexcept {}

bool is_guest_spawned(std::uint32_t) noexcept { return false; }
std::uint32_t active_guest_count() noexcept { return 0u; }
std::uint32_t active_player_count() noexcept { return g_is_guest.load(std::memory_order_relaxed) ? 2u : 1u; }
void spawn_guest(std::uint32_t, std::uint32_t) noexcept {}
void despawn_guest(std::uint32_t) noexcept {}
void despawn_all_guests() noexcept {}
void dropout() noexcept {}
void teleport_guest_to_p1(std::uint32_t) noexcept {}

bool remap_pad_slot(unsigned long query_slot, unsigned long& physical_slot) noexcept {
    physical_slot = query_slot;
    return true;
}
unsigned long query_raw_xinput(unsigned long, void*) noexcept { return 1167u; }
bool read_shared_xinput_state(unsigned long, void*, unsigned long&) noexcept { return false; }
bool read_shared_xinput_capabilities(unsigned long, void*, unsigned long&) noexcept { return false; }
void log_xinput_poll(const char*, unsigned long, unsigned long, unsigned long, const void*) noexcept {}
std::uint32_t get_player_pad(std::uint32_t player_slot) noexcept { return player_slot; }
void set_player_pad(std::uint32_t, std::uint32_t) noexcept {}
bool is_pad_connected(std::uint32_t) noexcept { return false; }

bool is_guest_rumble() noexcept { return g_guest_rumble.load(std::memory_order_relaxed); }
void set_guest_rumble(bool rumble) noexcept { g_guest_rumble.store(rumble, std::memory_order_relaxed); }
bool is_in_cas() noexcept { return false; }

bool is_online_session_blocking_splitscreen() noexcept { return false; }
void before_level_transition(std::uintptr_t, unsigned) noexcept {}
void on_window_closing() noexcept {}

} // namespace dingosdk::splitscreen
