#ifndef WB_SCRIPT_H
#define WB_SCRIPT_H

#include <cstdint>
#include <memory>

#include <map>
#include <optional>
#include <string>

#include <vector>
#include "waybox/applications.hpp"
#include "waybox/json.hpp"
#include "waybox/geometry.hpp"
#include "waybox/menu.hpp"
#include "waybox/server.h"

/*
 * Lua scripting (script.cpp; built with -Dlua). Scripts are opt-in:
 * $XDG_CONFIG_HOME/waybox/init.lua if it exists, then each file in
 * <waybox><scripts><script>...</script></scripts>. Without any, none of
 * this costs anything. Errors are logged and skipped; a call that runs past
 * its time budget is stopped, and a callback that keeps doing so is turned
 * off. See waybox-lua(5).
 */
void init_scripts(struct wb_server *server);
void finish_scripts(struct wb_server *server);
/* After a Reconfigure: scripts are loaded afresh (deferred while one runs). */
void scripts_reload(struct wb_server *server);

/* Events, delivered to scripts once the change is over (on idle). */
void script_window_event(struct wb_toplevel *toplevel, const char *change);
void script_desktop_event(struct wb_server *server);
void script_output_event(struct wb_server *server, const char *name, const char *change);

/* Policy hooks (wb.policy), called while Waybox decides: a script gives a
 * decision, nil leaves it to Waybox. No actions run during them. */
struct ScriptWindow {
	std::string app_id, title, tag;
	int width = 0, height = 0;
	bool dialog = false, xwayland = false;
};
/* wb.policy("rules"): the keys it set, over rc.xml's rule. */
bool script_rules(struct wb_server *server, const ScriptWindow &w, wb::AppRule *out);
/* wb.policy("place"): where (and how big) the new window goes. */
std::optional<wb::Rect> script_place(struct wb_server *server, const ScriptWindow &w,
		const wb::Rect &area, const wb::Rect &proposed);
/* wb.policy("layout"): windows changed: lay them out again (on idle,
 * once for several changes). */
void script_request_layout(struct wb_server *server);
/* wb.policy("bell"): what this ring does. false if the script left it to
 * rc.xml (or has no such policy); else `out` says: silent (it answered
 * false), or settings over rc.xml's (flash, color, duration, count,
 * width) and, if given, the command ("" for none). */
struct ScriptBell {
	bool silent = false;
	std::map<std::string, std::string> over;
	std::optional<std::string> command;
};
bool script_bell(struct wb_server *server, struct wb_toplevel *t, ScriptBell *out);
/* wb.on("bell"): delivered after the ring was dealt with; t may be null;
 * `skipped`: rings before it that came too soon to count. */
void script_bell_event(struct wb_server *server, struct wb_toplevel *t, int skipped);

/* SIGCHLD: programs scripts started (wb.spawn) that have ended. */
void scripts_reap(struct wb_server *server);

/* Menus (wb.menu_provider, wb.show_menu). A menu being opened: the
 * provider's items for `id`, or nullptr if no script provides it. */
std::unique_ptr<wb::MenuFile> script_build_menu(struct wb_server *server, const std::string &id);
/* The label a script gave the menu `id` (wb.menu_provider), or "". */
/* Whether a script gives the menu of that id. */
bool script_has_menu(const std::string &id);
std::string script_menu_label(struct wb_server *server, const std::string &id);
/* A menu entry a script gave a function was chosen. */
void script_menu_call(struct wb_server *server, int callback);
/* A new menu opens: drop the entry functions of the previous one. */
void script_menu_reset(struct wb_server *server);

/* Scripts' cards (wb.card). Keys go to the one that has the keyboard
 * (given when the script asks, or by a click on it): true if the key was
 * its (`modifiers`: Ctrl, Alt or Super held means no typing). */
bool script_card_key(struct wb_server *server, uint32_t sym, uint32_t modifiers);
bool script_card_has_keys();
/* The desktop's again (a shortcut ran). */
void script_card_release_keys();
/* A button pressed or released: true if it's a card's (a press on one
 * gives it the keyboard; elsewhere, the cards lose it). */
bool script_card_pointer(struct wb_server *server, bool pressed, double x, double y);
void script_card_motion(struct wb_server *server, double x, double y);

/* A key a script bound (wb.bind): true if one ran. */
bool script_key_binding(struct wb_server *server, uint32_t sym, uint32_t modifiers);

/* Agent tools from scripts (wb.mcp_tool; doc/agent-tools.md, "Scripts as
 * providers"): each script's tools a provider of their own, which the
 * compositor hosts. */
struct ScriptToolProvider {
	std::string id;        /* org.waybox.Waybox.script.<the script's name> */
	std::string manifest;  /* its manifest (the hub's format), the script's digest in it */
};
std::string script_provider_id(const std::string &script);
std::vector<ScriptToolProvider> script_tool_providers();
/* A provider's tools as MCP lists them (name, description, inputSchema). */
wb::json::Array script_tool_list(const std::string &provider);
/* A call, run under the scripts' time budget: MCP's result (content,
 * structuredContent, isError); nothing if there's no such tool. */
std::optional<wb::json::Object> script_tool_call(const std::string &provider, const std::string &tool,
		const wb::json::Object &args);
/* wb.policy("mcp"): why a call the hub allowed is refused, or nothing. */
std::optional<std::string> script_mcp_policy(const std::string &provider, const std::string &tool,
		const wb::json::Object &args);
#endif
