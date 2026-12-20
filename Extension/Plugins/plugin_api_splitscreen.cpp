#include "plugin_api.h"
#include "plugin_game.h"
#include "Extension/Splitscreen/splitscreen_model.h"
#include "lua.h"
#include "lualib.h"
#include <cstdint>
#include <string>

namespace dingosdk::plugins {
namespace {

std::uint32_t checked_guest_slot(lua_State* L, int index) {
    const lua_Integer slot = luaL_checkinteger(L, index);
    if (slot < 1 || slot > 3) luaL_argerror(L, index, "guest slot must be 1..3");
    return static_cast<std::uint32_t>(slot);
}

std::uint32_t checked_player_slot(lua_State* L, int index) {
    const lua_Integer slot = luaL_checkinteger(L, index);
    if (slot < 0 || slot > 3) luaL_argerror(L, index, "player slot must be 0..3");
    return static_cast<std::uint32_t>(slot);
}

std::uint32_t checked_pad_slot(lua_State* L, int index, bool allow_unassigned = false) {
    const lua_Integer pad = luaL_checkinteger(L, index);
    if (pad >= 0 && pad <= 3) return static_cast<std::uint32_t>(pad);
    if (allow_unassigned && pad == static_cast<lua_Integer>(splitscreen::kUnassignedPad)) {
        return splitscreen::kUnassignedPad;
    }
    luaL_argerror(L, index, allow_unassigned ? "pad slot must be 0..3 or 255" : "pad slot must be 0..3");
}

splitscreen::Layout checked_layout(lua_State* L, int index) {
    const std::string text = checked_text(L, index, 32, "the layout");
    const auto parsed = splitscreen::parse_layout_strict(text);
    if (!parsed) luaL_argerror(L, index, "layout must be 'horizontal', 'vertical', or 'multi_monitor'");
    return *parsed;
}

splitscreen::AudioMode checked_audio_mode(lua_State* L, int index) {
    const std::string text = checked_text(L, index, 32, "the audio mode");
    const auto parsed = splitscreen::parse_audio_mode_strict(text);
    if (!parsed) luaL_argerror(L, index, "audio mode must be 'full_both', 'spatial_pan', or 'mute_guest'");
    return *parsed;
}

// ---- reskate.process.* (permission: "process") --------------------------------------------------

static int proc_enable(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.enable");
    game_of(plugin).splitscreen_enable(lua_toboolean(L, 1) != 0);
    return 0;
}

static int proc_is_enabled(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.is_enabled");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_enabled());
    return 1;
}

static int proc_spawn_guest(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.spawn_guest");
    const std::uint32_t slot = checked_guest_slot(L, 1);
    const std::uint32_t pad = lua_isnoneornil(L, 2) ? 0u : checked_pad_slot(L, 2, true);
    game_of(plugin).splitscreen_spawn_guest(slot, pad);
    return 0;
}

static int proc_despawn_guest(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.despawn_guest");
    game_of(plugin).splitscreen_despawn_guest(checked_guest_slot(L, 1));
    return 0;
}

static int proc_despawn_all_guests(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.despawn_all_guests");
    game_of(plugin).splitscreen_despawn_all_guests();
    return 0;
}

static int proc_is_guest_spawned(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.is_guest_spawned");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_guest_spawned(checked_guest_slot(L, 1)));
    return 1;
}

static int proc_active_guest_count(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.active_guest_count");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_active_guest_count()));
    return 1;
}

static int proc_active_player_count(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.active_player_count");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_active_player_count()));
    return 1;
}

static int proc_is_join_prompt_armed(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.is_join_prompt_armed");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_join_prompt_armed());
    return 1;
}

static int proc_is_guest(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.is_guest");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_guest());
    return 1;
}

static int proc_guest_slot(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.guest_slot");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_guest_slot()));
    return 1;
}

static int proc_is_active(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.is_active");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_active());
    return 1;
}

static int proc_dropout(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.dropout");
    game_of(plugin).splitscreen_dropout();
    return 0;
}

static int proc_teleport_guest_to_p1(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.teleport_guest_to_p1");
    game_of(plugin).splitscreen_teleport_guest_to_p1(checked_guest_slot(L, 1));
    return 0;
}

static int proc_set_verbose_logging(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.set_verbose_logging");
    game_of(plugin).splitscreen_set_verbose_logging(lua_toboolean(L, 1) != 0);
    return 0;
}

static int proc_is_verbose_logging(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.is_verbose_logging");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_verbose_logging());
    return 1;
}

static int proc_get_map_switch_status(lua_State* L) {
    auto& plugin = permitted(L, "process", "reskate.process.get_map_switch_status");
    const auto st = game_of(plugin).splitscreen_get_map_switch_status();
    lua_createtable(L, 0, 3);
    lua_pushboolean(L, st.active);
    lua_setfield(L, -2, "active");
    lua_pushinteger(L, static_cast<lua_Integer>(st.active_slot));
    lua_setfield(L, -2, "active_slot");
    lua_pushlstring(L, st.map.data(), st.map.size());
    lua_setfield(L, -2, "map");
    return 1;
}

// ---- reskate.window.* (permission: "window") ----------------------------------------------------

static int win_set_layout(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.set_layout");
    game_of(plugin).splitscreen_set_layout(splitscreen::layout_name(checked_layout(L, 1)));
    return 0;
}

static int win_get_layout(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.get_layout");
    const auto layout = game_of(plugin).splitscreen_get_layout();
    lua_pushlstring(L, layout.data(), layout.size());
    return 1;
}

static int win_monitor_count(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.monitor_count");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_monitor_count()));
    return 1;
}

static int win_get_monitors_info(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.get_monitors_info");
    const auto monitors = game_of(plugin).splitscreen_get_monitors_info();
    lua_createtable(L, static_cast<int>(monitors.size()), 0);
    for (std::size_t i = 0; i < monitors.size(); ++i) {
        const auto& m = monitors[i];
        lua_createtable(L, 0, 5);
        lua_pushinteger(L, static_cast<lua_Integer>(m.index));
        lua_setfield(L, -2, "index");
        lua_pushlstring(L, m.name.data(), m.name.size());
        lua_setfield(L, -2, "name");
        lua_pushinteger(L, static_cast<lua_Integer>(m.width));
        lua_setfield(L, -2, "width");
        lua_pushinteger(L, static_cast<lua_Integer>(m.height));
        lua_setfield(L, -2, "height");
        lua_pushboolean(L, m.is_primary);
        lua_setfield(L, -2, "is_primary");
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }
    return 1;
}

static int win_identify_monitors(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.identify_monitors");
    game_of(plugin).splitscreen_identify_monitors();
    return 0;
}

static int win_get_primary_monitor(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.get_primary_monitor");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_get_primary_monitor()));
    return 1;
}

static int win_get_player_monitor(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.get_player_monitor");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_get_player_monitor(checked_player_slot(L, 1))));
    return 1;
}

static int win_set_player_monitor(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.set_player_monitor");
    const std::uint32_t slot = checked_player_slot(L, 1);
    const lua_Integer mon = luaL_checkinteger(L, 2);
    if (mon < 0) luaL_argerror(L, 2, "monitor index must be non-negative");
    game_of(plugin).splitscreen_set_player_monitor(slot, static_cast<std::uint32_t>(mon));
    return 0;
}

static int win_get_monitor_layout(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.get_monitor_layout");
    const lua_Integer mon = luaL_checkinteger(L, 1);
    if (mon < 0) luaL_argerror(L, 1, "monitor index must be non-negative");
    const auto layout = game_of(plugin).splitscreen_get_monitor_layout(static_cast<std::size_t>(mon));
    lua_pushlstring(L, layout.data(), layout.size());
    return 1;
}

static int win_set_monitor_layout(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.set_monitor_layout");
    const lua_Integer mon = luaL_checkinteger(L, 1);
    if (mon < 0) luaL_argerror(L, 1, "monitor index must be non-negative");
    game_of(plugin).splitscreen_set_monitor_layout(
        static_cast<std::size_t>(mon), splitscreen::layout_name(checked_layout(L, 2)));
    return 0;
}

static int win_is_in_cas(lua_State* L) {
    auto& plugin = permitted(L, "window", "reskate.window.is_in_cas");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_in_cas());
    return 1;
}

// ---- reskate.input.* (permission: "input") ------------------------------------------------------

static int inp_get_player_pad(lua_State* L) {
    auto& plugin = permitted(L, "input", "reskate.input.get_player_pad");
    lua_pushinteger(L, static_cast<lua_Integer>(game_of(plugin).splitscreen_get_player_pad(checked_player_slot(L, 1))));
    return 1;
}

static int inp_set_player_pad(lua_State* L) {
    auto& plugin = permitted(L, "input", "reskate.input.set_player_pad");
    const std::uint32_t slot = checked_player_slot(L, 1);
    const std::uint32_t pad = checked_pad_slot(L, 2, false);
    game_of(plugin).splitscreen_set_player_pad(slot, pad);
    return 0;
}

static int inp_is_pad_connected(lua_State* L) {
    auto& plugin = permitted(L, "input", "reskate.input.is_pad_connected");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_pad_connected(checked_pad_slot(L, 1, false)));
    return 1;
}

static int inp_is_guest_rumble(lua_State* L) {
    auto& plugin = permitted(L, "input", "reskate.input.is_guest_rumble");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_guest_rumble());
    return 1;
}

static int inp_set_guest_rumble(lua_State* L) {
    auto& plugin = permitted(L, "input", "reskate.input.set_guest_rumble");
    game_of(plugin).splitscreen_set_guest_rumble(lua_toboolean(L, 1) != 0);
    return 0;
}

// ---- reskate.audio.* (permission: "audio") ------------------------------------------------------

static int aud_set_mode(lua_State* L) {
    auto& plugin = permitted(L, "audio", "reskate.audio.set_mode");
    game_of(plugin).splitscreen_set_audio_mode(splitscreen::audio_mode_name(checked_audio_mode(L, 1)));
    return 0;
}

static int aud_get_mode(lua_State* L) {
    auto& plugin = permitted(L, "audio", "reskate.audio.get_mode");
    const auto mode = game_of(plugin).splitscreen_get_audio_mode();
    lua_pushlstring(L, mode.data(), mode.size());
    return 1;
}

static int aud_set_inverted(lua_State* L) {
    auto& plugin = permitted(L, "audio", "reskate.audio.set_inverted");
    game_of(plugin).splitscreen_set_audio_inverted(lua_toboolean(L, 1) != 0);
    return 0;
}

static int aud_is_inverted(lua_State* L) {
    auto& plugin = permitted(L, "audio", "reskate.audio.is_inverted");
    lua_pushboolean(L, game_of(plugin).splitscreen_is_audio_inverted());
    return 1;
}

} // namespace

void install_splitscreen_api([[maybe_unused]] Plugin& plugin, lua_State* L) {
    add_functions(L, "process", {
        {"enable", proc_enable},
        {"is_enabled", proc_is_enabled},
        {"spawn_guest", proc_spawn_guest},
        {"despawn_guest", proc_despawn_guest},
        {"despawn_all_guests", proc_despawn_all_guests},
        {"is_guest_spawned", proc_is_guest_spawned},
        {"active_guest_count", proc_active_guest_count},
        {"active_player_count", proc_active_player_count},
        {"is_join_prompt_armed", proc_is_join_prompt_armed},
        {"get_map_switch_status", proc_get_map_switch_status},
        {"is_guest", proc_is_guest},
        {"guest_slot", proc_guest_slot},
        {"is_active", proc_is_active},
        {"dropout", proc_dropout},
        {"teleport_guest_to_p1", proc_teleport_guest_to_p1},
        {"set_verbose_logging", proc_set_verbose_logging},
        {"is_verbose_logging", proc_is_verbose_logging},
    });

    add_functions(L, "window", {
        {"set_layout", win_set_layout},
        {"get_layout", win_get_layout},
        {"monitor_count", win_monitor_count},
        {"get_monitors_info", win_get_monitors_info},
        {"identify_monitors", win_identify_monitors},
        {"get_primary_monitor", win_get_primary_monitor},
        {"get_player_monitor", win_get_player_monitor},
        {"set_player_monitor", win_set_player_monitor},
        {"get_monitor_layout", win_get_monitor_layout},
        {"set_monitor_layout", win_set_monitor_layout},
        {"is_in_cas", win_is_in_cas},
    });

    add_functions(L, "input", {
        {"get_player_pad", inp_get_player_pad},
        {"set_player_pad", inp_set_player_pad},
        {"is_pad_connected", inp_is_pad_connected},
        {"is_guest_rumble", inp_is_guest_rumble},
        {"set_guest_rumble", inp_set_guest_rumble},
    });

    add_functions(L, "audio", {
        {"set_mode", aud_set_mode},
        {"get_mode", aud_get_mode},
        {"set_inverted", aud_set_inverted},
        {"is_inverted", aud_is_inverted},
    });
}

} // namespace dingosdk::plugins
