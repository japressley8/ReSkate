#include "plugin_api.h"
#include "plugin_game.h"
#include "Extension/Splitscreen/splitscreen_model.h"
#include "lua.h"
#include "lualib.h"
#include <cmath>

namespace dingosdk::plugins {
namespace {

bool valid_setting_token(std::string_view value, bool allow_spaces) noexcept {
    if (value.empty() || value.size() > 64) return false;
    for (const unsigned char ch : value) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-' ||
                        (allow_spaces && ch == ' ');
        if (!ok) return false;
    }
    return true;
}

Plugin& require_graphics_client(lua_State* L, const char* fn) {
    auto& plugin = permitted(L, "graphics", fn);
    if (is_authority(plugin)) luaL_error(L, "reskate.graphics is client phase only");
    return plugin;
}

std::size_t checked_monitor_index(lua_State* L, int index) {
    luaL_checktype(L, index, LUA_TNUMBER);
    const double raw = lua_tonumber(L, index);
    if (!std::isfinite(raw) || raw < 0.0 || raw >= static_cast<double>(splitscreen::kMaxMonitors) || std::floor(raw) != raw) {
        luaL_argerror(L, index, "monitor index must be an integer 0..3");
    }
    return static_cast<std::size_t>(raw);
}

static int apply_tier_setting(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.apply_tier_setting");
    const std::string key = checked_text(L, 1, 64, "the setting key");
    const std::string value = checked_text(L, 2, 64, "the setting value");
    if (!valid_setting_token(key, true)) luaL_argerror(L, 1, "invalid setting key");
    if (!valid_setting_token(value, false)) luaL_argerror(L, 2, "invalid setting value");
    std::string error;
    const bool ok = game_of(plugin).graphics_apply_tier_setting(plugin.id(), key, value, error);
    if (!error.empty()) luaL_error(L, "%s", error.c_str());
    lua_pushboolean(L, ok);
    return 1;
}

static int read_tier_setting(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.read_tier_setting");
    const std::string key = checked_text(L, 1, 64, "the setting key");
    if (!valid_setting_token(key, true)) luaL_argerror(L, 1, "invalid setting key");
    const auto value = game_of(plugin).graphics_read_tier_setting(key);
    lua_pushlstring(L, value.data(), value.size());
    return 1;
}

static int request_tier_rebuild(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.request_tier_rebuild");
    game_of(plugin).graphics_request_tier_rebuild();
    return 0;
}

static int get_graphics_presets(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.get_graphics_presets");
    const auto presets = game_of(plugin).graphics_presets();
    push_texts(L, presets);
    return 1;
}

static int is_monitor_windows_hdr_enabled(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.is_monitor_windows_hdr_enabled");
    luaL_checktype(L, 1, LUA_TNUMBER);
    const double raw = lua_tonumber(L, 1);
    if (!std::isfinite(raw) || raw < 0.0 || raw >= 16.0 || std::floor(raw) != raw) {
        luaL_argerror(L, 1, "monitor index must be an integer from 0 to 15");
    }
    lua_pushboolean(L, game_of(plugin).graphics_monitor_windows_hdr(static_cast<std::size_t>(raw)));
    return 1;
}

static int get_graphics_preset(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.get_graphics_preset");
    const auto preset = game_of(plugin).graphics_get_preset();
    lua_pushlstring(L, preset.data(), preset.size());
    return 1;
}

static int set_graphics_preset(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.set_graphics_preset");
    const std::string preset = checked_text(L, 1, 32, "the graphics preset");
    if (!splitscreen::is_valid_graphics_preset(preset))
        luaL_argerror(L, 1, "preset must be 'Low', 'Medium', 'High', 'Ultra', or 'Custom'");
    game_of(plugin).graphics_set_preset(preset);
    return 0;
}

static int get_target_framerate(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.get_target_framerate");
    const auto fps = game_of(plugin).graphics_get_target_framerate();
    lua_pushlstring(L, fps.data(), fps.size());
    return 1;
}

static int set_target_framerate(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.set_target_framerate");
    const std::string fps = checked_text(L, 1, 32, "the target framerate");
    if (!splitscreen::is_valid_target_framerate_input(fps))
        luaL_argerror(L, 1, "target framerate must be 30..240 FPS");
    game_of(plugin).graphics_set_target_framerate(fps);
    return 0;
}

static int is_show_fps(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.is_show_fps");
    lua_pushboolean(L, game_of(plugin).graphics_is_show_fps());
    return 1;
}

static int set_show_fps(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.set_show_fps");
    game_of(plugin).graphics_set_show_fps(plugin.id(), lua_toboolean(L, 1) != 0);
    return 0;
}

static int is_hdr_enabled(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.is_hdr_enabled");
    lua_pushboolean(L, game_of(plugin).graphics_is_hdr_enabled());
    return 1;
}

static int is_monitor_hdr_enabled(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.is_monitor_hdr_enabled");
    lua_pushboolean(L, game_of(plugin).graphics_is_monitor_hdr(checked_monitor_index(L, 1)));
    return 1;
}

static int set_monitor_hdr_enabled(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.set_monitor_hdr_enabled");
    game_of(plugin).graphics_set_monitor_hdr(checked_monitor_index(L, 1), lua_toboolean(L, 2) != 0);
    return 0;
}

static int is_splitscreen_profile_active(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.is_splitscreen_profile_active");
    lua_pushboolean(L, game_of(plugin).graphics_is_splitscreen_profile_active());
    return 1;
}

static int set_splitscreen_profile_active(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.set_splitscreen_profile_active");
    game_of(plugin).graphics_set_splitscreen_profile_active(lua_toboolean(L, 1) != 0);
    return 0;
}

static int get_frame_work_ms(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.get_frame_work_ms");
    const auto stats = game_of(plugin).graphics_get_frame_work_ms();
    if (!stats.valid) {
        lua_pushnumber(L, 0.0);
        lua_pushnumber(L, 0.0);
        return 2;
    }
    lua_pushnumber(L, static_cast<lua_Number>(stats.avg_ms));
    lua_pushnumber(L, static_cast<lua_Number>(stats.p99_ms));
    return 2;
}

static int get_frame_present_ms(lua_State* L) {
    auto& plugin = require_graphics_client(L, "reskate.graphics.get_frame_present_ms");
    const auto stats = game_of(plugin).graphics_get_frame_present_ms();
    if (!stats.valid) {
        lua_pushnumber(L, 0.0);
        lua_pushnumber(L, 0.0);
        return 2;
    }
    lua_pushnumber(L, static_cast<lua_Number>(stats.avg_ms));
    lua_pushnumber(L, static_cast<lua_Number>(stats.p99_ms));
    return 2;
}

} // namespace

void install_graphics_api([[maybe_unused]] Plugin& plugin, lua_State* L) {
    add_functions(L, "graphics", {
        {"apply_tier_setting", apply_tier_setting},
        {"read_tier_setting", read_tier_setting},
        {"request_tier_rebuild", request_tier_rebuild},
        {"get_graphics_presets", get_graphics_presets},
        {"is_monitor_windows_hdr_enabled", is_monitor_windows_hdr_enabled},
        {"get_graphics_preset", get_graphics_preset},
        {"set_graphics_preset", set_graphics_preset},
        {"get_target_framerate", get_target_framerate},
        {"set_target_framerate", set_target_framerate},
        {"is_show_fps", is_show_fps},
        {"set_show_fps", set_show_fps},
        {"is_hdr_enabled", is_hdr_enabled},
        {"is_monitor_hdr_enabled", is_monitor_hdr_enabled},
        {"set_monitor_hdr_enabled", set_monitor_hdr_enabled},
        {"is_splitscreen_profile_active", is_splitscreen_profile_active},
        {"set_splitscreen_profile_active", set_splitscreen_profile_active},
        {"get_frame_work_ms", get_frame_work_ms},
        {"get_frame_present_ms", get_frame_present_ms},
    });
}

} // namespace dingosdk::plugins
