/*
 * Lua scripting: see script.h and waybox-lua(5).
 *
 * One Lua state, on the compositor's thread. Safety and cost:
 * - scripts run as the user, with the whole standard library;
 * - nothing runs unless a script is there; each event is a vector lookup;
 * - every call into Lua has a time budget (an instruction-count hook checks
 *   the clock); a call past it is stopped, and a callback stopped three
 *   times in a row is turned off;
 * - errors are logged with the script's file and line, and skipped;
 * - notification events are delivered on idle, after the change that
 *   caused them is over, so a script acting on a window can't pull it from
 *   under the code still handling it; windows are reached through handles
 *   that look the window up by id each time (nil once it's gone);
 * - a Reconfigure started from a script reloads scripts only once that
 *   script has returned.
 */
#include "waybox/unique_fd.hpp"
#include "script.h"
#include "waybox/agent_tools_provider.hpp"

#include "waybox/wlroots.hpp"
#include "config.h"

#ifdef HAVE_LUA

#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/wait.h>
#include <filesystem>
#include <set>
#include <unistd.h>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <lua.hpp>
#include <glib.h>

#include "waybox/glib_ptr.hpp"

#include "../agent/json_schema.hpp"
#include "waybox/agent_compositor.hpp"
#include "waybox/atomic_file.hpp"
#include "waybox/json.hpp"

#include "waybox/action.hpp"
#include "waybox/keychain.hpp"
#include "waybox/desktop_popup.hpp"
#include "waybox/ask.hpp"
#include "waybox/notifier.hpp"
#include "waybox/script_card.hpp"
#include "waybox/menu_widget.hpp"
#include "waybox/style.hpp"
#include "waybox/session_lock.h"
#include "waybox/proc_group.hpp"
#include "waybox/stall.hpp"
#include "waybox/xdg_shell.h"
#include "waybox/contains.hpp"

#if LUA_VERSION_NUM < 502
#define lua_rawlen lua_objlen
#define lua_absindex(L, i) ((i) > 0 || (i) <= LUA_REGISTRYINDEX ? (i) : lua_gettop(L) + (i) + 1)
#endif

namespace {

constexpr int kHookInstructions = 1000;
constexpr int kStrikes = 3;           /* overruns in a row before a callback goes */
constexpr int kMaxDepth = 16;         /* scripts calling actions calling scripts */
const char *kTooLong = "waybox: took longer than its time budget";
const char *kWindowMeta = "waybox.window";

struct Event {
	std::string name;        /* "window.new", "desktop.switch", ... */
	std::string window_id;   /* window events */
	std::string app_id, title;
	wb::DesktopIndex desktop;
	std::string output;
	int skipped = 0;         /* bell */
};

struct Timer {
	int id = 0;
	int ref = LUA_NOREF;
	int period_ms = 0;       /* 0: once */
	struct wl_event_source *source = nullptr;
};

/* A program a script started (wb.spawn): its output, read as it comes,
 * and its end, then the script's callback. */
struct Spawn {
	pid_t pid = -1;
	wb::UniqueFd fd;
	struct wl_event_source *source = nullptr;  /* its output */
	struct wl_event_source *grace = nullptr;   /* ended, output still open */
	std::string out;
	bool truncated = false, eof = false, exited = false;
	int status = 0;
	int ref = LUA_NOREF;                        /* the callback (or none) */
};

constexpr int kMaxSpawns = 16;
constexpr size_t kMaxOutput = 1 << 20;
/* Read per turn of the event loop: a program writing nonstop doesn't keep
 * the compositor from the rest (the next turn reads on). */
constexpr size_t kReadPerTurn = 64 * 1024;

/* Programs started and not yet reaped, whatever became of the script that
 * started them (a reload): reaped on SIGCHLD all the same. The limit on
 * running programs counts these, not only the current script's. */
std::vector<pid_t> unreaped;

/* Programs being stopped (Waybox exiting): their process groups sent
 * SIGTERM, then SIGKILL; each leader kept unreaped till then, so that its
 * group's id is still its own. */
struct Stopping {
	pid_t pid;
};
std::vector<Stopping> stopping;

/* An old script's programs' output, after a reload: still read (and
 * dropped) till they close it, so one that prints isn't killed by a
 * broken pipe (a scratchpad's terminal logging to its stdout). */
struct Drain {
	wb::UniqueFd fd;
	struct wl_event_source *source = nullptr;
};
std::vector<Drain> drains;

int drain_readable(int fd, uint32_t mask, void *) {
	char buf[8192];
	for (size_t turn = 0;;) {
		if (turn >= kReadPerTurn)
			return 0;  /* more next turn */
		ssize_t n = read(fd, buf, sizeof buf);
		if (n > 0) {
			turn += static_cast<size_t>(n);
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EINTR) && !(mask & WL_EVENT_HANGUP))
			return 0;
		break;  /* closed (or an error) */
	}
	for (auto it = drains.begin(); it != drains.end(); ++it) {
		if (it->fd.get() == fd) {
			wl_event_source_remove(it->source);
			drains.erase(it);  /* (its descriptor closed with it) */
			break;
		}
	}
	return 0;
}

void close_drains() {
	for (Drain &d : drains)
		wl_event_source_remove(d.source);
	drains.clear();
}

struct Binding {
	uint32_t sym = 0, modifiers = 0;
	int ref = LUA_NOREF;
};

/* A tool a script offers agents (wb.mcp_tool), as it declared it. */
struct ScriptTool {
	std::string name, title, description, sensitivity, reach;
	bool untrusted = true;
	wb::json::Value schema;  /* its arguments' (JSON Schema) */
	int run = LUA_NOREF;     /* none: turned off (it kept running too long) */
};

/* A script's tools: a provider of their own (doc/agent-tools.md, "Scripts
 * as providers"), its manifest built from their declarations and pinned to
 * the bytes of the file that ran. */
/* Files by path, each with its digest ("sha256:…"): what a script loaded. */
using FileDigests = std::map<std::string, std::string>;

struct ToolScript {
	std::string name, path, digest;  /* digest: "sha256:" and the file's */
	std::string refused;             /* why it can't offer tools ("" if it can) */
	std::vector<ScriptTool> tools;
	/* The code it loaded (require, dofile, loadfile, a C module) as it
	 * loaded, and since from its tools' runs: in its manifest, so pinned
	 * with its approval. */
	FileDigests loads;
};

/* A script's card (wb.card), open. */
struct OpenCard {
	int id = 0;
	std::string script;  /* the file that opened it */
	bool field = false;
	std::unique_ptr<wb::ScriptCard> card;
	int ref = LUA_NOREF;  /* on_answer */
	struct wl_event_source *timer = nullptr;
};

/* A script's notification (wb.notify): its functions. */
struct NoteRefs {
	int on_action = LUA_NOREF, on_closed = LUA_NOREF;
};

constexpr size_t kMaxCardsPerScript = 3;
constexpr size_t kMaxCards = 8;
constexpr size_t kMaxNoteActions = 8;
constexpr double kNoteBurst = 10;  /* notifications at once; then one a second */

struct State {
	struct wb_server *server = nullptr;
	lua_State *L = nullptr;
	std::unordered_map<std::string, std::vector<int>> handlers;
	std::vector<Binding> bindings;
	std::vector<std::unique_ptr<Timer>> timers;
	std::vector<std::unique_ptr<Spawn>> spawns;
	int next_timer = 1;
	std::unordered_map<int, int> strikes;
	std::deque<Event> queue;
	struct wl_event_source *idle = nullptr;
	struct wl_event_source *reload_idle = nullptr;
	int depth = 0;
	bool reload_pending = false;
	bool in_policy = false;            /* deciding: no actions */
	std::unordered_map<std::string, int> policies;
	struct wl_event_source *layout_idle = nullptr;
	double deadline = 0;
	int budget_ms = 10;
	/* The running call is past its budget: every coroutine's hook stops it at
	 * each instruction till the outermost call has returned, so that nothing
	 * that caught the stop (pcall, a coroutine, __close) goes on. */
	bool stopped = false;
	std::string stop_message;      /* where it was stopped, first */
	size_t collecting_was = 0;     /* `collecting` as the outermost call began */
	std::unordered_map<std::string, int> menu_providers;  /* menu id -> function */
	std::unordered_map<std::string, std::string> menu_labels;  /* menu id -> label */
	std::unordered_map<int, int> menu_callbacks;          /* entry id -> function */
	std::vector<ToolScript> tool_scripts;  /* those with tools, in load order */
	int loading = -1;                      /* the file loading now (its index), or none */
	/* What's loaded is noted in each of these: the script loading, and
	 * each module loading within it (nested requires). */
	std::vector<FileDigests> collecting;
	std::unordered_map<std::string, FileDigests> module_files;  /* a module's, its requires' too */
	int running_tool = -1;   /* the script whose tool runs now (its index), or none */
	std::vector<OpenCard> cards;  /* the one put up or clicked last, last */
	bool card_press = false;      /* the last press was a card's (so its release is) */
	std::unordered_map<uint64_t, NoteRefs> notes;  /* by the notifier's handle */
	double note_tokens = kNoteBurst;
	double note_refilled = 0;
	struct wl_event_source *providers_idle = nullptr;
};

/* Menu entry ids go on across reloads, so an entry from before one finds
 * nothing rather than another script's function. */
int next_menu_callback = 1;
/* Likewise cards' ids; and which state a notifier's reply is for. */
int next_card = 1;
int generation = 0;
/* "No notification daemon" logged (until one answers). */
bool no_daemon_logged = false;

State *g = nullptr;

void close_state();
void open_state(struct wb_server *server);

/* ---- calling into Lua ---------------------------------------------- */

void budget_hook(lua_State *L, lua_Debug *);

#if LUA_VERSION_NUM >= 504
constexpr const char *kThreadsKey = "waybox.threads";
#endif

/* The hook, every `count` instructions, on every coroutine (LuaJIT has one
 * hook for them all; in Lua 5.4 and 5.5 each has its own: `current`'s, the
 * main one and those the scripts made, tracked below). */
void set_hooks(lua_State *current, int count) {
	lua_sethook(current, budget_hook, LUA_MASKCOUNT, count);
#if LUA_VERSION_NUM >= 504
	lua_sethook(g->L, budget_hook, LUA_MASKCOUNT, count);
	luaL_checkstack(current, 4, nullptr);
	lua_getfield(current, LUA_REGISTRYINDEX, kThreadsKey);
	if (lua_istable(current, -1)) {
		lua_pushnil(current);
		while (lua_next(current, -2) != 0) {
			if (lua_State *co = lua_tothread(current, -2))
				lua_sethook(co, budget_hook, LUA_MASKCOUNT, count);
			lua_pop(current, 1);
		}
	}
	lua_pop(current, 1);
#endif
}

void budget_hook(lua_State *L, lua_Debug *) {
	if (g == nullptr || g->depth == 0 ||
			(!g->stopped && wb::monotonic_ms() <= g->deadline))
		return;
	if (!g->stopped) {
		g->stopped = true;
		luaL_where(L, 0);
		lua_pushfstring(L, "%s%s (%d ms)", lua_tostring(L, -1), kTooLong, g->budget_ms);
		luaL_traceback(L, L, lua_tostring(L, -1), 0);
		g->stop_message = lua_tostring(L, -1);
		lua_pop(L, 3);
		set_hooks(L, 1);
	}
	luaL_error(L, "%s", kTooLong);
}

/* A call into Lua while this lives; the outermost sets the deadline, and
 * ends a stop. */
struct Budget {
	Budget() {
		if (g->depth++ == 0) {
			g->deadline = wb::monotonic_ms() + g->budget_ms;
			g->collecting_was = g->collecting.size();
		}
	}
	~Budget() {
		if (--g->depth > 0 || !g->stopped)
			return;
		g->stopped = false;
		set_hooks(g->L, kHookInstructions);
		/* (a require that was stopped didn't get to finish) */
		if (g->collecting.size() > g->collecting_was)
			g->collecting.resize(g->collecting_was);
	}
	Budget(const Budget &) = delete;
	Budget &operator=(const Budget &) = delete;
};

int traceback(lua_State *L) {
	const char *msg = lua_tostring(L, 1);
	luaL_traceback(L, L, msg ? msg : "(error object is not a string)", 1);
	return 1;
}

/* A function kept under `ref`, let go by what held it (once: the number is
 * the next function's then). */
void release(int ref) {
	if (g == nullptr || g->L == nullptr || ref == LUA_NOREF)
		return;
	g->strikes.erase(ref);
	luaL_unref(g->L, LUA_REGISTRYINDEX, ref);
}

void forget(int ref);

void schedule_reload();

/* Call the function under `ref` with what `push` pushes; false on an error
 * (logged). Its `nresults` results go to `read` (before they go). The time
 * budget runs from the outermost call. `deciding`: a policy, during which
 * actions are refused (it decides, it doesn't act). `error`, if given: the
 * error's message, first line. */
bool call_results(int ref, const std::function<int(lua_State *)> &push, int nresults,
		const std::function<void(lua_State *)> &read, const char *what, bool deciding,
		std::string *error = nullptr) {
	if (g == nullptr || g->L == nullptr || ref == LUA_NOREF || g->depth >= kMaxDepth ||
			g->stopped) {
		if (error != nullptr)
			*error = ref == LUA_NOREF ? "turned off" : "not now (scripts calling scripts too deep)";
		return false;
	}
	lua_State *L = g->L;
	wb::StallScope timing(deciding ? "script-policy" : "script");
	lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
	int function = lua_gettop(L);
	lua_pushcfunction(L, traceback);
	int base = lua_gettop(L);
	lua_pushvalue(L, function);
	int n = push ? push(L) : 0;
	bool ok, stopped;
	{
		Budget budget;
		bool was = g->in_policy;
		g->in_policy = was || deciding;
		ok = lua_pcall(L, n, nresults, base) == 0;
		g->in_policy = was;
		stopped = g->stopped;
	}
	if (ok && !stopped) {
		g->strikes.erase(ref);
		if (read)
			read(L);
	} else {
		const char *msg = stopped ? g->stop_message.c_str() : lua_tostring(L, -1);
		std::string m = msg ? msg : "(no message)";
		wlr_log(WLR_ERROR, "wb-script error in %s: %s", what, m.c_str());
		if (error != nullptr)
			*error = m.substr(0, m.find('\n'));  /* (not the traceback) */
		/* (not another function's strike, if this one was let go as it ran
		 * and its number given to that) */
		lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
		if (stopped && lua_rawequal(L, -1, function) && ++g->strikes[ref] >= kStrikes) {
			wlr_log(WLR_ERROR, "wb-script %s turned off: it kept running too long", what);
			forget(ref);
		}
	}
	lua_settop(L, function - 1);
	if (!deciding && g->depth == 0 && g->reload_pending)
		schedule_reload();
	return ok && !stopped;
}

bool call(int ref, const std::function<int(lua_State *)> &push, const char *what) {
	return call_results(ref, push, 0, nullptr, what, false);
}

bool call_policy(int ref, const std::function<int(lua_State *)> &push, int nresults,
		const std::function<void(lua_State *)> &read, const char *what) {
	return call_results(ref, push, nresults, read, what, true);
}

/* A callback that's turned off: out of the list that holds it, and released.
 * (In none: what called it holds it, and releases it.) */
void forget(int ref) {
	bool held = std::erase_if(g->policies, [ref](const auto &p) { return p.second == ref; }) > 0;
	for (auto &[name, refs] : g->handlers)
		held |= std::erase(refs, ref) > 0;
	for (auto it = g->menu_providers.begin(); it != g->menu_providers.end();) {
		if (it->second == ref) {
			g->menu_labels.erase(it->first);
			it = g->menu_providers.erase(it);
			held = true;
		} else {
			++it;
		}
	}
	held |= std::erase_if(g->menu_callbacks, [ref](const auto &c) { return c.second == ref; }) > 0;
	held |= std::erase_if(g->bindings, [ref](const Binding &b) { return b.ref == ref; }) > 0;
	for (ToolScript &ts : g->tool_scripts)
		for (ScriptTool &t : ts.tools)
			if (t.run == ref) {
				t.run = LUA_NOREF;  /* (listed still: its calls answered as turned off) */
				held = true;
			}
	for (auto &[h, refs] : g->notes)
		if (refs.on_action == ref) {
			refs.on_action = LUA_NOREF;
			held = true;
		}
	for (auto it = g->timers.begin(); it != g->timers.end(); ++it)
		if ((*it)->ref == ref) {
			wl_event_source_remove((*it)->source);
			g->timers.erase(it);
			held = true;
			break;
		}
	if (held)
		release(ref);
}

/* ---- windows --------------------------------------------------------- */

struct wb_toplevel *window_by_id(const std::string &id) {
	struct wb_toplevel *t;
	wl_list_for_each(t, &g->server->toplevels, link)
		if (t->mapped && t->foreign_toplevel_handle != nullptr &&
				id == t->foreign_toplevel_handle->identifier)
			return t;
	return nullptr;
}

void push_window(lua_State *L, struct wb_toplevel *t) {
	if (t == nullptr || t->foreign_toplevel_handle == nullptr) {
		lua_pushnil(L);
		return;
	}
	const char *id = t->foreign_toplevel_handle->identifier;
	size_t len = strlen(id) + 1;
	auto *ud = static_cast<char *>(lua_newuserdata(L, len));
	memcpy(ud, id, len);
	luaL_getmetatable(L, kWindowMeta);
	lua_setmetatable(L, -2);
}

const char *window_id_arg(lua_State *L, int index) {
	return static_cast<const char *>(luaL_checkudata(L, index, kWindowMeta));
}

/* t[key] pushed, without metamethods (so nothing here can raise a Lua
 * error past C++ objects). */
void raw_field(lua_State *L, int t, const char *key) {
	lua_pushstring(L, key);
	lua_rawget(L, t);
}

std::string string_field(lua_State *L, int t, const char *key) {
	raw_field(L, t, key);
	std::string s;
	if (lua_type(L, -1) == LUA_TSTRING || lua_type(L, -1) == LUA_TNUMBER)
		s = lua_tostring(L, -1);
	lua_pop(L, 1);
	return s;
}

/* An rc.xml action by name, with the options in the table at `params`
 * (0: none): command, to, direction, wrap, follow. */
std::optional<wb::Action> make_script_action(lua_State *L, const char *name, int params) {
	bool table = params > 0 && lua_istable(L, params);
	auto action = wb::make_action(name, table ? string_field(L, params, "command") : "");
	if (!action || !table)
		return action;
	if (std::string to = string_field(L, params, "to"); !to.empty())
		action->set_option("to", to);
	if (std::string d = string_field(L, params, "direction"); !d.empty())
		action->set_option("direction", d);
	for (const char *k : {"wrap", "follow"}) {
		raw_field(L, params, k);
		if (lua_isboolean(L, -1))
			action->set_option(k, lua_toboolean(L, -1) ? "yes" : "no");
		lua_pop(L, 1);
	}
	return action;
}

/* Run a named action (rc.xml's), on `target` or the focused window. */
bool run_named_action(lua_State *L, const char *name, int params, struct wb_toplevel *target) {
	auto action = make_script_action(L, name, params);
	if (!action)
		return false;
	struct wb_server *server = g->server;
	if (session_locked(server))
		return false;  /* as bindings: nothing behind the lock screen */
	if (g->in_policy) {
		wlr_log(WLR_ERROR, "wb-script: no actions in a policy (%s)", name);
		return false;
	}
	struct wb_toplevel *saved = server->action_window;
	server->action_window = target;
	wb::run_action(*action, server);
	server->action_window = saved;
	return true;
}

int window_action(lua_State *L) {
	std::string id = window_id_arg(L, 1);
	const char *name = luaL_checkstring(L, 2);
	struct wb_toplevel *t = window_by_id(id);
	lua_pushboolean(L, t != nullptr && run_named_action(L, name, lua_gettop(L) >= 3 ? 3 : 0, t));
	return 1;
}

int window_focus(lua_State *L) {
	struct wb_toplevel *t = window_by_id(window_id_arg(L, 1));
	if (t != nullptr && !session_locked(g->server) && !g->in_policy)
		focus_toplevel(t);
	lua_pushboolean(L, t != nullptr);
	return 1;
}

/* w:close(), w:raise(), ...: shortcuts for the actions of those names. */
int window_shortcut(lua_State *L) {
	const char *name = lua_tostring(L, lua_upvalueindex(1));
	struct wb_toplevel *t = window_by_id(window_id_arg(L, 1));
	lua_pushboolean(L, t != nullptr && run_named_action(L, name, 0, t));
	return 1;
}

int window_move_to_desktop(lua_State *L);
int window_set_geometry(lua_State *L);

int window_index(lua_State *L) {
	std::string id = window_id_arg(L, 1);
	const char *key = luaL_checkstring(L, 2);
	if (strcmp(key, "id") == 0) {
		lua_pushstring(L, id.c_str());
		return 1;
	}
	if (strcmp(key, "action") == 0) {
		lua_pushcfunction(L, window_action);
		return 1;
	}
	if (strcmp(key, "focus") == 0) {
		lua_pushcfunction(L, window_focus);
		return 1;
	}
	if (strcmp(key, "move_to_desktop") == 0) {
		lua_pushcfunction(L, window_move_to_desktop);
		return 1;
	}
	if (strcmp(key, "set_geometry") == 0) {
		lua_pushcfunction(L, window_set_geometry);
		return 1;
	}
	static const std::unordered_map<std::string, const char *> shortcuts = {
		{"close", "Close"}, {"raise", "Raise"}, {"lower", "Lower"},
		{"minimize", "Iconify"}, {"toggle_maximize", "ToggleMaximize"},
		{"toggle_fullscreen", "Fullscreen"}, {"toggle_decorations", "ToggleDecorations"},
		{"toggle_omnipresent", "ToggleOmnipresent"}, {"shade", "Shade"},
		{"unshade", "Unshade"},
	};
	if (auto s = shortcuts.find(key); s != shortcuts.end()) {
		lua_pushstring(L, s->second);
		lua_pushcclosure(L, window_shortcut, 1);
		return 1;
	}
	struct wb_toplevel *t = window_by_id(id);
	if (t == nullptr) {
		lua_pushnil(L);  /* the window is gone */
		return 1;
	}
	std::string k = key;
	if (k == "app_id")
		lua_pushstring(L, view_app_id(t) ? view_app_id(t) : "");
	else if (k == "title")
		lua_pushstring(L, view_title(t) ? view_title(t) : "");
	else if (k == "tag")
		lua_pushstring(L, t->tag.c_str());
	else if (k == "x")
		lua_pushinteger(L, t->geometry.x);
	else if (k == "y")
		lua_pushinteger(L, t->geometry.y);
	else if (k == "width")
		lua_pushinteger(L, t->geometry.width);
	else if (k == "height")
		lua_pushinteger(L, t->geometry.height);
	else if (k == "desktop")
		lua_pushinteger(L, t->desktop.number());
	else if (k == "omnipresent")
		lua_pushboolean(L, t->omnipresent);
	else if (k == "minimized")
		lua_pushboolean(L, t->minimized);
	else if (k == "maximized")
		lua_pushboolean(L, t->max_horz && t->max_vert);
	else if (k == "fullscreen")
		lua_pushboolean(L, t->fullscreen);
	else if (k == "focused")
		lua_pushboolean(L, first_toplevel(g->server) == t);
	else if (k == "xwayland")
		lua_pushboolean(L, t->kind == wb_view_kind::Xwayland);
	else
		lua_pushnil(L);
	return 1;
}

/* w:move_to_desktop(n) */
int window_move_to_desktop(lua_State *L) {
	struct wb_toplevel *t = window_by_id(window_id_arg(L, 1));
	lua_Integer n = luaL_checkinteger(L, 2);
	lua_newtable(L);
	lua_pushstring(L, std::to_string(n).c_str());
	lua_setfield(L, -2, "to");
	lua_pushboolean(L, 0);
	lua_setfield(L, -2, "follow");
	lua_pushboolean(L, t != nullptr && run_named_action(L, "SendToDesktop", lua_gettop(L), t));
	return 1;
}

/* w:set_geometry{x=, y=, width=, height=}: any of them; the window leaves
 * maximized/tiled first. Sizes are of the window's contents. */
int window_set_geometry(lua_State *L) {
	struct wb_toplevel *t = window_by_id(window_id_arg(L, 1));
	luaL_checktype(L, 2, LUA_TTABLE);
	if (t == nullptr || t->fullscreen || session_locked(g->server) || g->in_policy) {
		lua_pushboolean(L, 0);
		return 1;
	}
	if (t->tiled)
		untile_toplevel(t, false);
	if (t->max_horz || t->max_vert)
		set_toplevel_maximized(t, wb::MaxAxes::none());
	auto field = [L](const char *k, int fallback) {
		lua_getfield(L, 2, k);
		int v = lua_isnumber(L, -1) ? static_cast<int>(lua_tointeger(L, -1)) : fallback;
		lua_pop(L, 1);
		return v;
	};
	int w = field("width", t->geometry.width), h = field("height", t->geometry.height);
	t->geometry.x = std::clamp(field("x", t->geometry.x), -100000, 100000);
	t->geometry.y = std::clamp(field("y", t->geometry.y), -100000, 100000);
	if (w >= 1 && h >= 1 && (w != t->geometry.width || h != t->geometry.height)) {
		t->geometry.width = std::min(w, 32767);
		t->geometry.height = std::min(h, 32767);
		view_set_size(t, t->geometry.width, t->geometry.height);
	}
	position_toplevel(t);
	lua_pushboolean(L, 1);
	return 1;
}

int window_eq(lua_State *L) {
	lua_pushboolean(L, strcmp(window_id_arg(L, 1), window_id_arg(L, 2)) == 0);
	return 1;
}

int window_tostring(lua_State *L) {
	std::string id = window_id_arg(L, 1);
	struct wb_toplevel *t = window_by_id(id);
	lua_pushfstring(L, "window %s (%s)", id.c_str(),
			t != nullptr && view_app_id(t) ? view_app_id(t) : "gone");
	return 1;
}

/* ---- the wb module ---------------------------------------------------- */

int wb_on(lua_State *L) {
	const char *name = luaL_checkstring(L, 1);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	static const std::unordered_set<std::string> known = {"window.new", "window.close",
		"window.focus", "window.title", "desktop.switch", "output.added", "output.removed",
		"bell"};
	if (!known.contains(name))
		return luaL_error(L, "unknown event: %s", name);
	lua_pushvalue(L, 2);
	g->handlers[name].push_back(luaL_ref(L, LUA_REGISTRYINDEX));
	return 0;
}

int wb_windows(lua_State *L) {
	lua_newtable(L);
	int i = 1;
	struct wb_toplevel *t;
	wl_list_for_each(t, &g->server->focus_order, focus_link) {
		if (!t->mapped || t->foreign_toplevel_handle == nullptr)
			continue;
		push_window(L, t);
		lua_rawseti(L, -2, i++);
	}
	return 1;
}

int wb_focused(lua_State *L) {
	push_window(L, first_toplevel(g->server));
	return 1;
}

int wb_desktop(lua_State *L) {
	lua_newtable(L);
	/* The desktop of the monitor desktop actions act on (the focused
	 * window's, else the pointer's): with shared desktops, the one shown. */
	wb::DesktopIndex cur, last;
	desktop_action_state(g->server, &cur, &last);
	lua_pushinteger(L, cur.number());
	lua_setfield(L, -2, "current");
	lua_pushinteger(L, desktop_count(g->server));
	lua_setfield(L, -2, "count");
	/* monitors = { ["DP-1"] = 2, ... }: each monitor's (#367). */
	lua_newtable(L);
	struct wb_output *o;
	wl_list_for_each(o, &g->server->outputs, link) {
		if (!o->wlr_output->enabled)
			continue;
		lua_pushinteger(L, output_desktop(g->server, o->wlr_output).number());
		lua_setfield(L, -2, o->wlr_output->name);
	}
	lua_setfield(L, -2, "monitors");
	return 1;
}

int wb_outputs(lua_State *L) {
	lua_newtable(L);
	int i = 1;
	struct wb_output *o;
	wl_list_for_each(o, &g->server->outputs, link) {
		lua_newtable(L);
		lua_pushstring(L, o->wlr_output->name);
		lua_setfield(L, -2, "name");
		lua_pushinteger(L, o->geometry.x);
		lua_setfield(L, -2, "x");
		lua_pushinteger(L, o->geometry.y);
		lua_setfield(L, -2, "y");
		lua_pushinteger(L, o->geometry.width);
		lua_setfield(L, -2, "width");
		lua_pushinteger(L, o->geometry.height);
		lua_setfield(L, -2, "height");
		lua_pushnumber(L, o->wlr_output->scale);
		lua_setfield(L, -2, "scale");
		lua_rawseti(L, -2, i++);
	}
	return 1;
}

int wb_action(lua_State *L) {
	const char *name = luaL_checkstring(L, 1);
	struct wb_toplevel *target = nullptr;
	if (lua_gettop(L) >= 3 && !lua_isnil(L, 3)) {
		target = window_by_id(window_id_arg(L, 3));
		if (target == nullptr) {
			lua_pushboolean(L, 0);
			return 1;
		}
	}
	lua_pushboolean(L, run_named_action(L, name, lua_gettop(L) >= 2 ? 2 : 0, target));
	return 1;
}

int wb_bind(lua_State *L) {
	const char *key = luaL_checkstring(L, 1);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	Binding b;
	wb_parse_key_combo(key, &b.sym, &b.modifiers);
	if (b.sym == 0)
		return luaL_error(L, "not a key: %s", key);
	lua_pushvalue(L, 2);
	b.ref = luaL_ref(L, LUA_REGISTRYINDEX);
	g->bindings.push_back(b);
	return 0;
}

int on_timer(void *data) {
	auto *timer = static_cast<Timer *>(data);
	int id = timer->id, ref = timer->ref;
	call(ref, nullptr, "a timer");
	/* (It may have been cancelled, or turned off, meanwhile.) */
	for (auto it = g->timers.begin(); it != g->timers.end(); ++it) {
		if ((*it)->id != id)
			continue;
		if ((*it)->period_ms > 0) {
			wl_event_source_timer_update((*it)->source, (*it)->period_ms);
		} else {
			wl_event_source_remove((*it)->source);
			release((*it)->ref);
			g->timers.erase(it);
		}
		break;
	}
	return 0;
}

int add_timer(lua_State *L, bool repeat) {
	lua_Integer ms = luaL_checkinteger(L, 1);
	luaL_checktype(L, 2, LUA_TFUNCTION);
	if (ms < (repeat ? 10 : 0))
		return luaL_error(L, "a %s needs at least %d ms", repeat ? "repeating timer" : "timer",
				repeat ? 10 : 0);
	auto timer = std::make_unique<Timer>();
	timer->id = g->next_timer++;
	timer->period_ms = repeat ? static_cast<int>(ms) : 0;
	lua_pushvalue(L, 2);
	timer->ref = luaL_ref(L, LUA_REGISTRYINDEX);
	timer->source = wl_event_loop_add_timer(g->server->wl_event_loop, on_timer, timer.get());
	if (timer->source == nullptr) {
		release(timer->ref);
		return luaL_error(L, "no timer");
	}
	wl_event_source_timer_update(timer->source, ms > 0 ? static_cast<int>(ms) : 1);
	lua_pushinteger(L, timer->id);
	g->timers.push_back(std::move(timer));
	return 1;
}

int wb_timer(lua_State *L) { return add_timer(L, false); }
int wb_every(lua_State *L) { return add_timer(L, true); }

int wb_cancel(lua_State *L) {
	lua_Integer id = luaL_checkinteger(L, 1);
	for (auto it = g->timers.begin(); it != g->timers.end(); ++it)
		if ((*it)->id == id) {
			wl_event_source_remove((*it)->source);
			release((*it)->ref);
			g->timers.erase(it);
			break;
		}
	return 0;
}

std::string concat_args(lua_State *L) {
	std::string out;
	int n = lua_gettop(L);
	for (int i = 1; i <= n; ++i) {
		if (i > 1)
			out += " ";
		lua_getglobal(L, "tostring");
		lua_pushvalue(L, i);
		lua_call(L, 1, 1);
		const char *s = lua_tostring(L, -1);
		out += s ? s : "";
		lua_pop(L, 1);
	}
	return out;
}

int wb_log(lua_State *L) {
	wlr_log(WLR_INFO, "wb-script: %s", concat_args(L).c_str());
	return 0;
}

void spawn_drop(Spawn *s) {
	if (s->source != nullptr)
		wl_event_source_remove(s->source);
	if (s->grace != nullptr)
		wl_event_source_remove(s->grace);
	s->fd.reset();
	release(s->ref);
	if (g != nullptr)
		std::erase_if(g->spawns, [s](const auto &p) { return p.get() == s; });
}

/* Ended and its output read (or the grace time over): the callback. */
void spawn_finish(Spawn *s) {
	int ref = s->ref;
	s->ref = LUA_NOREF;
	std::string out = std::move(s->out);
	bool truncated = s->truncated;
	int code = WIFEXITED(s->status) ? WEXITSTATUS(s->status)
			: WIFSIGNALED(s->status) ? -WTERMSIG(s->status) : -1;
	spawn_drop(s);
	if (ref != LUA_NOREF) {
		call(ref, [&](lua_State *L) {
			lua_pushlstring(L, out.data(), out.size());
			lua_pushinteger(L, code);
			lua_pushboolean(L, truncated);
			return 3;
		}, "a spawn callback");
		release(ref);
	}
}

int spawn_readable(int fd, uint32_t mask, void *data) {
	wb::StallScope timing("spawn-read");
	auto *s = static_cast<Spawn *>(data);
	char buf[8192];
	for (size_t turn = 0;;) {
		if (turn >= kReadPerTurn)
			return 0;  /* more next turn (still readable: called again) */
		ssize_t n = read(fd, buf, sizeof buf);
		if (n > 0) {
			turn += static_cast<size_t>(n);
			size_t room = kMaxOutput - std::min(kMaxOutput, s->out.size());
			s->out.append(buf, std::min(room, static_cast<size_t>(n)));
			if (static_cast<size_t>(n) > room)
				s->truncated = true;
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EINTR) && !(mask & WL_EVENT_HANGUP))
			return 0;
		break;  /* end of output (or an error) */
	}
	wl_event_source_remove(s->source);
	s->source = nullptr;
	s->fd.reset();
	s->eof = true;
	if (s->exited)
		spawn_finish(s);
	return 0;
}

/* wb.spawn(command, callback): command is a string (run by sh) or a list
 * (argv); the callback gets (output, exit code, truncated). Never waits. */
int wb_spawn(lua_State *L) {
	if (!lua_isstring(L, 1) && !lua_istable(L, 1))
		return luaL_error(L, "wb.spawn: a command string or a list of arguments");
	if (lua_gettop(L) >= 2 && !lua_isnil(L, 2))
		luaL_checktype(L, 2, LUA_TFUNCTION);
	if (static_cast<int>(unreaped.size()) >= kMaxSpawns) {
		lua_pushnil(L);
		lua_pushstring(L, "too many programs still running");
		return 2;
	}
	std::vector<std::string> argv;
	if (lua_isstring(L, 1)) {
		argv = {"/bin/sh", "-c", lua_tostring(L, 1)};
	} else {
		for (int i = 1; i <= static_cast<int>(lua_rawlen(L, 1)); ++i) {
			lua_rawgeti(L, 1, i);
			if (!lua_isstring(L, -1))
				return luaL_error(L, "wb.spawn: argument %d isn't a string", i);
			argv.emplace_back(lua_tostring(L, -1));
			lua_pop(L, 1);
		}
		if (argv.empty())
			return luaL_error(L, "wb.spawn: an empty command");
	}
	int fds[2];
	if (pipe2(fds, O_CLOEXEC) != 0)
		return luaL_error(L, "wb.spawn: %s", strerror(errno));
	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return luaL_error(L, "wb.spawn: %s", strerror(errno));
	}
	if (pid == 0) {
		/* Its own process group: stopped with what it started. */
		setpgid(0, 0);
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, nullptr);
		int devnull = open("/dev/null", O_RDONLY);
		if (devnull >= 0)
			dup2(devnull, 0);
		dup2(fds[1], 1);
		std::vector<char *> args;
		for (std::string &a : argv)
			args.push_back(a.data());
		args.push_back(nullptr);
		execvp(args[0], args.data());
		_exit(127);
	}
	close(fds[1]);
	setpgid(pid, pid);  /* also on this side: a stop before it ran reaches it */
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
	unreaped.push_back(pid);
	auto s = std::make_unique<Spawn>();
	s->pid = pid;
	s->fd.reset(fds[0]);
	if (lua_gettop(L) >= 2 && lua_isfunction(L, 2)) {
		lua_pushvalue(L, 2);
		s->ref = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	s->source = wl_event_loop_add_fd(g->server->wl_event_loop, s->fd.get(),
			WL_EVENT_READABLE, spawn_readable, s.get());
	g->spawns.push_back(std::move(s));
	lua_pushinteger(L, pid);
	return 1;
}

/* wb.policy(name, fn): "place", "rules", "layout", "bell" or "mcp"; nil
 * removes it. */
int wb_policy(lua_State *L) {
	std::string name = luaL_checkstring(L, 1);
	if (name != "place" && name != "rules" && name != "layout" && name != "bell" && name != "mcp")
		return luaL_error(L, "unknown policy: %s", name.c_str());
	if (auto old = g->policies.find(name); old != g->policies.end()) {
		release(old->second);
		g->policies.erase(old);
	}
	if (!lua_isnil(L, 2)) {
		luaL_checktype(L, 2, LUA_TFUNCTION);
		lua_pushvalue(L, 2);
		g->policies[name] = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	if (name == "layout")
		script_request_layout(g->server);
	return 0;
}

int wb_relayout(lua_State *) {
	script_request_layout(g->server);
	return 0;
}

/* wb.go_to_desktop(n) */
int wb_go_to_desktop(lua_State *L) {
	lua_Integer n = luaL_checkinteger(L, 1);
	lua_newtable(L);
	lua_pushstring(L, std::to_string(n).c_str());
	lua_setfield(L, -2, "to");
	lua_pushboolean(L, run_named_action(L, "GoToDesktop", lua_gettop(L), nullptr));
	return 1;
}

/* ---- menus and the on-screen display ---------------------------------- */

constexpr const char *kScriptMenuId = "wb.show_menu";
constexpr size_t kMaxMenuItems = 500;
constexpr int kMaxMenuDepth = 8;

/* The action of the entry whose table is at `item`: a function, an action
 * name, or {name, command=..., to=...}. */
void entry_action(lua_State *L, int item, wb::MenuItem &out) {
	raw_field(L, item, "action");
	int a = lua_gettop(L);
	if (lua_isfunction(L, a)) {
		lua_pushvalue(L, a);
		int ref = luaL_ref(L, LUA_REGISTRYINDEX);
		int id = next_menu_callback++;
		g->menu_callbacks[id] = ref;
		wb::Action call{wb::ActionType::ScriptCall};
		call.options = wb::ScriptOptions{id};
		out.actions.push_back(call);
	} else if (lua_type(L, a) == LUA_TSTRING) {
		if (auto action = make_script_action(L, lua_tostring(L, a), 0))
			out.actions.push_back(*action);
		else
			wlr_log(WLR_ERROR, "wb-script menu: no action %s", lua_tostring(L, a));
	} else if (lua_istable(L, a)) {
		lua_rawgeti(L, a, 1);
		std::string name = lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "";
		lua_pop(L, 1);
		if (auto action = make_script_action(L, name.c_str(), a))
			out.actions.push_back(*action);
		else
			wlr_log(WLR_ERROR, "wb-script menu: no action %s", name.c_str());
	}
	lua_pop(L, 1);
}

/* The items in the array at `t` into `menu`; nested submenus go into
 * `file` as <menu id>/<n>. */
void build_items(lua_State *L, int t, wb::Menu &menu, wb::MenuFile &file, int &serial,
		int depth) {
	if (!lua_checkstack(L, 8))
		return;
	size_t n = lua_rawlen(L, t);
	for (size_t i = 1; i <= n && menu.items.size() < kMaxMenuItems; i++) {
		lua_rawgeti(L, t, static_cast<int>(i));
		int it = lua_gettop(L);
		if (!lua_istable(L, it)) {
			lua_pop(L, 1);
			continue;
		}
		wb::MenuItem item;
		item.label = string_field(L, it, "label");
		item.icon = string_field(L, it, "icon");
		raw_field(L, it, "separator");
		bool separator = lua_toboolean(L, -1);
		lua_pop(L, 1);
		raw_field(L, it, "submenu");
		int sub = lua_gettop(L);
		if (separator) {
			item.kind = wb::MenuItem::Kind::Separator;
		} else if (lua_istable(L, sub) && depth < kMaxMenuDepth) {
			wb::Menu child;
			child.id = menu.id + "/" + std::to_string(serial++);
			child.label = item.label;
			build_items(L, sub, child, file, serial, depth + 1);
			item.kind = wb::MenuItem::Kind::Submenu;
			item.submenu_id = child.id;
			file.menus.push_back(std::move(child));
		} else if (lua_type(L, sub) == LUA_TSTRING) {
			/* Another menu by id: menu.xml's or a provider's. */
			item.kind = wb::MenuItem::Kind::Submenu;
			item.submenu_id = lua_tostring(L, sub);
		} else {
			item.kind = wb::MenuItem::Kind::Entry;
			entry_action(L, it, item);
		}
		lua_pop(L, 2);  /* submenu, item */
		menu.items.push_back(std::move(item));
	}
}

/* A menu with only a note in it (a provider that failed or gave nothing). */
void note_only(wb::Menu &menu, const char *note) {
	wb::MenuItem item;
	item.kind = wb::MenuItem::Kind::Separator;
	item.label = note;
	menu.items.push_back(std::move(item));
}

/* wb.menu_provider(id, fn, label): the menu `id` is fn's items, built
 * each time it opens; nil removes it. */
int wb_menu_provider(lua_State *L) {
	luaL_checkstring(L, 1);
	if (!lua_isnil(L, 2))
		luaL_checktype(L, 2, LUA_TFUNCTION);
	luaL_optstring(L, 3, "");
	std::string id = lua_tostring(L, 1);
	g->menu_labels.erase(id);
	if (!lua_isnil(L, 2) && lua_type(L, 3) == LUA_TSTRING)
		g->menu_labels[id] = lua_tostring(L, 3);
	if (auto old = g->menu_providers.find(id); old != g->menu_providers.end()) {
		release(old->second);
		g->menu_providers.erase(old);
	}
	if (!lua_isnil(L, 2)) {
		lua_pushvalue(L, 2);
		g->menu_providers[id] = luaL_ref(L, LUA_REGISTRYINDEX);
	}
	return 0;
}

/* wb.show_menu(items, {x=, y=, window=}): open a menu (at the pointer by
 * default); with `window`, its rc.xml actions act on that window. */
int wb_show_menu(lua_State *L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	struct wb_server *server = g->server;
	struct wb_toplevel *target = nullptr;
	int x = static_cast<int>(server->cursor->cursor->x);
	int y = static_cast<int>(server->cursor->cursor->y);
	if (lua_istable(L, 2)) {
		raw_field(L, 2, "window");
		if (!lua_isnil(L, -1)) {
			target = window_by_id(window_id_arg(L, -1));
			if (target == nullptr) {
				lua_pushboolean(L, 0);
				return 1;
			}
		}
		lua_pop(L, 1);
		raw_field(L, 2, "x");
		if (lua_isnumber(L, -1))
			x = static_cast<int>(lua_tointeger(L, -1));
		lua_pop(L, 1);
		raw_field(L, 2, "y");
		if (lua_isnumber(L, -1))
			y = static_cast<int>(lua_tointeger(L, -1));
		lua_pop(L, 1);
	}
	if (g->in_policy) {
		wlr_log(WLR_ERROR, "%s", "wb-script: no menus in a policy");
		lua_pushboolean(L, 0);
		return 1;
	}
	if (session_locked(server) || server->config == nullptr) {
		lua_pushboolean(L, 0);
		return 1;
	}
	bool ok = false;
	{
		server->menu.reset();  /* it may show the previous script menu */
		server->menu_target = nullptr;
		server->script_menu = std::make_unique<wb::MenuFile>();
		wb::StallScope timing("menu");
		/* (Its constructor drops the previous menu's entry functions:
		 * build this one's after it.) */
		auto widget = std::make_unique<wb::MenuWidget>(server, *server->script_menu,
				wb::menu_style_from_theme(server->config->theme),
				server->config->menu_behavior);
		wb::Menu root;
		root.id = kScriptMenuId;
		int serial = 1;
		build_items(L, 1, root, *server->script_menu, serial, 0);
		if (!root.items.empty()) {
			server->script_menu->menus.push_back(std::move(root));
			ok = widget->open(kScriptMenuId, x, y);
		}
		if (ok) {
			server->menu = std::move(widget);
			server->preview_menu.reset();  /* (the old widget, gone, may have shown it) */
			server->menu_target = target;
		}
	}
	lua_pushboolean(L, ok);
	return 1;
}

/* wb.osd{text=, level=, max=, icon=, ms=, id=}: a level (volume, brightness)
 * with its bar and icon. */
int osd_level(lua_State *L) {
	wb::DesktopPopup::Level l;
	lua_Integer ms = 1500;
	lua_getfield(L, 1, "text");
	if (!lua_isnil(L, -1))
		l.label = luaL_checkstring(L, -1);
	lua_getfield(L, 1, "icon");
	if (!lua_isnil(L, -1))
		l.icon = luaL_checkstring(L, -1);
	lua_getfield(L, 1, "level");
	if (!lua_isnil(L, -1))
		l.level = static_cast<double>(luaL_checknumber(L, -1));
	lua_getfield(L, 1, "max");
	if (!lua_isnil(L, -1))
		l.max = static_cast<double>(luaL_checknumber(L, -1));
	lua_getfield(L, 1, "ms");
	if (!lua_isnil(L, -1))
		ms = luaL_checkinteger(L, -1);
	lua_getfield(L, 1, "id");
	if (!lua_isnil(L, -1))
		l.id = luaL_checkstring(L, -1);
	lua_pop(L, 6);
	/* (NaN: none; a boost up to 4x, a level within it) */
	if (l.level && !(*l.level == *l.level))
		l.level.reset();
	l.max = l.max == l.max ? std::clamp(l.max, 1.0, 4.0) : 1.0;
	if (l.level)
		l.level = std::clamp(*l.level, 0.0, l.max);
	if (g->in_policy) {
		wlr_log(WLR_ERROR, "%s", "wb-script: no on-screen display in a policy");
		return 0;
	}
	struct wb_server *server = g->server;
	if (l.label.empty() && !l.level) {
		if (server->desktop_popup != nullptr)
			server->desktop_popup->hide();
		return 0;
	}
	if (ms <= 0)
		ms = 1500;
	if (server->desktop_popup == nullptr)
		server->desktop_popup = std::make_unique<wb::DesktopPopup>(server, wb_osd_style(server));
	server->desktop_popup->show_level(l, static_cast<int>(std::min<lua_Integer>(ms, 60000)));
	return 0;
}

/* wb.osd(text[, ms]): show text for a moment, as the desktop name shows;
 * "" hides it. A table: a level (osd_level). */
int wb_osd(lua_State *L) {
	if (lua_istable(L, 1))
		return osd_level(L);
	luaL_checkstring(L, 1);
	lua_Integer ms = luaL_optinteger(L, 2, 1500);
	if (g->in_policy) {
		wlr_log(WLR_ERROR, "%s", "wb-script: no on-screen display in a policy");
		return 0;
	}
	struct wb_server *server = g->server;
	std::string text = lua_tostring(L, 1);
	if (text.empty()) {
		if (server->desktop_popup != nullptr)
			server->desktop_popup->hide();
		return 0;
	}
	if (ms <= 0)
		ms = 1500;
	wb_show_popup(server, text, static_cast<int>(std::min<lua_Integer>(ms, 60000)));
	return 0;
}

/* ---- cards and notifications ----------------------------------------- */

/* The script file a call came from (its name): the innermost Lua function
 * on the stack that's from a file. */
std::string caller_script(lua_State *L) {
	lua_Debug ar;
	for (int level = 1; lua_getstack(L, level, &ar); ++level)
		if (lua_getinfo(L, "S", &ar) && ar.source != nullptr && ar.source[0] == '@')
			return std::filesystem::path(ar.source + 1).filename().string();
	return "a script";
}

std::string opt_string(lua_State *L, int t, const char *key) {
	lua_getfield(L, t, key);
	std::string v;
	if (!lua_isnil(L, -1)) {
		if (lua_type(L, -1) != LUA_TSTRING && lua_type(L, -1) != LUA_TNUMBER)
			luaL_error(L, "%s: a string expected", key);
		v = lua_tostring(L, -1);
	}
	lua_pop(L, 1);
	return v;
}

/* The function under `key` kept (or none). */
int opt_function(lua_State *L, int t, const char *key) {
	lua_getfield(L, t, key);
	if (lua_isnil(L, -1)) {
		lua_pop(L, 1);
		return LUA_NOREF;
	}
	if (!lua_isfunction(L, -1))
		luaL_error(L, "%s: a function expected", key);
	return luaL_ref(L, LUA_REGISTRYINDEX);
}

/* A list of strings under `key`, at most `max`. */
std::vector<std::string> opt_strings(lua_State *L, int t, const char *key, size_t max) {
	std::vector<std::string> out;
	lua_getfield(L, t, key);
	if (!lua_isnil(L, -1)) {
		if (!lua_istable(L, -1))
			luaL_error(L, "%s: a list of strings expected", key);
		for (int i = 1;; ++i) {
			lua_rawgeti(L, -1, i);
			if (lua_isnil(L, -1)) {
				lua_pop(L, 1);
				break;
			}
			if (lua_type(L, -1) != LUA_TSTRING)
				luaL_error(L, "%s: a list of strings expected", key);
			out.emplace_back(lua_tostring(L, -1));
			lua_pop(L, 1);
		}
		if (out.size() > max)
			luaL_error(L, "%s: at most %d", key, static_cast<int>(max));
	}
	lua_pop(L, 1);
	return out;
}

std::vector<OpenCard>::iterator find_card(int id) {
	return std::ranges::find(g->cards, id, &OpenCard::id);
}

/* Answered (`answer` >= 0), or closed by its script (-1): gone, then its
 * function told (an answer only). */
void card_finish(int id, int answer) {
	if (g == nullptr)
		return;
	auto it = find_card(id);
	if (it == g->cards.end())
		return;
	int ref = it->ref;
	bool field = it->field;
	std::string text = it->card->text();
	if (it->timer != nullptr)
		wl_event_source_remove(it->timer);
	g->cards.erase(it);
	if (answer >= 0)
		wlr_log(WLR_INFO, "wb-script-card answer %d: %d", id, answer);
	if (ref == LUA_NOREF)
		return;
	if (answer >= 0)
		call(ref, [&](lua_State *L) {
			lua_pushinteger(L, answer);
			if (!field)
				return 1;
			lua_pushstring(L, text.c_str());
			return 2;
		}, "a card's on_answer");
	release(ref);
}

/* The keyboard to that card (0: to none). */
void card_keys_to(int id) {
	for (OpenCard &c : g->cards)
		c.card->set_has_keys(c.id == id);
}

int on_card_timer(void *data) {
	card_finish(static_cast<int>(reinterpret_cast<intptr_t>(data)), 0);
	return 0;
}

/* wb.card{title=, body=, icon=, buttons=, default=, field=, focus=, ms=,
 * on_answer=}: a card (script_card.hpp); its id, or nil and why. */
int wb_card(lua_State *L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	wb::ScriptCard::Spec spec;
	spec.from = caller_script(L);
	spec.title = opt_string(L, 1, "title");
	spec.body = opt_string(L, 1, "body");
	spec.icon = opt_string(L, 1, "icon");
	spec.buttons = opt_strings(L, 1, "buttons", wb::ScriptCard::kMaxButtons);
	lua_getfield(L, 1, "default");
	spec.default_button = lua_isnil(L, -1) ? 1 : static_cast<int>(luaL_checkinteger(L, -1));
	lua_getfield(L, 1, "field");
	if (lua_isboolean(L, -1)) {
		spec.field = lua_toboolean(L, -1);
	} else if (lua_type(L, -1) == LUA_TSTRING) {
		spec.field = true;
		spec.placeholder = lua_tostring(L, -1);
	} else if (lua_istable(L, -1)) {
		spec.field = true;
		spec.text = opt_string(L, -1, "text");
		spec.placeholder = opt_string(L, -1, "placeholder");
		if (spec.text.size() > wb::ScriptCard::kMaxText)
			spec.text.resize(wb::ScriptCard::kMaxText);  /* (may cut a character: shown as is) */
	} else if (!lua_isnil(L, -1)) {
		return luaL_error(L, "field: true, a placeholder or a table expected");
	}
	lua_getfield(L, 1, "focus");
	bool focus = lua_toboolean(L, -1);
	lua_getfield(L, 1, "ms");
	lua_Integer ms = lua_isnil(L, -1) ? 0 : luaL_checkinteger(L, -1);
	lua_pop(L, 4);
	if (spec.title.empty() && spec.body.empty())
		return luaL_argerror(L, 1, "a card needs a title or a body");
	auto refuse = [L](const char *why) {
		lua_pushnil(L);
		lua_pushstring(L, why);
		return 2;
	};
	if (g->in_policy) {
		wlr_log(WLR_ERROR, "%s", "wb-script: no card in a policy");
		return refuse("not in a policy");
	}
	struct wb_server *server = g->server;
	if (session_locked(server))
		return refuse("the screen is locked");
	if (g->cards.size() >= kMaxCards)
		return refuse("too many cards open");
	if (std::ranges::count(g->cards, spec.from, &OpenCard::script) >=
			static_cast<long>(kMaxCardsPerScript))
		return refuse("too many cards open (at most 3 a script)");
	OpenCard c;
	c.id = next_card++;
	c.script = spec.from;
	c.field = spec.field;
	c.ref = opt_function(L, 1, "on_answer");
	c.card = std::make_unique<wb::ScriptCard>(server, wb_osd_style(server), std::move(spec),
			static_cast<int>(g->cards.size()));
	if (ms > 0) {
		c.timer = wl_event_loop_add_timer(server->wl_event_loop, on_card_timer,
				reinterpret_cast<void *>(static_cast<intptr_t>(c.id)));
		if (c.timer != nullptr)
			wl_event_source_timer_update(c.timer, static_cast<int>(std::min<lua_Integer>(ms, 3600000)));
	}
	int id = c.id;
	g->cards.push_back(std::move(c));
	ask_raise();  /* (a consent card stays above) */
	if (focus && !ask_has_keys())
		card_keys_to(id);
	lua_pushinteger(L, id);
	return 1;
}

/* wb.close_card(id): closed, its function not called; whether it was open. */
int wb_close_card(lua_State *L) {
	int id = static_cast<int>(luaL_checkinteger(L, 1));
	bool open = find_card(id) != g->cards.end();
	card_finish(id, -1);
	lua_pushboolean(L, open);
	return 1;
}

wb::Notifier &notifier() {
	return *wb_notifier(g->server);  /* (its callers have seen that glib is there) */
}

const char *close_reason(uint32_t r) {
	switch (r) {
	case 1:
		return "expired";
	case 2:
		return "dismissed";
	default:
		return "closed";
	}
}

/* A notification's functions let go (ended, or replaced). */
void drop_note(uint64_t h) {
	auto it = g->notes.find(h);
	if (it == g->notes.end())
		return;
	NoteRefs r = it->second;
	g->notes.erase(it);
	release(r.on_action);
	release(r.on_closed);
}

/* wb.notify{summary=, body=, icon=, urgency=, ms=, replaces=, actions=,
 * on_action=, on_closed=}: a notification; its id, or nil and why. */
int wb_notify(lua_State *L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	wb::Notifier::Note n;
	std::string script = caller_script(L);
	n.app = "Waybox: " + script;
	n.summary = opt_string(L, 1, "summary");
	if (n.summary.empty())
		return luaL_argerror(L, 1, "a notification needs a summary");
	n.body = opt_string(L, 1, "body");
	n.icon = opt_string(L, 1, "icon");
	std::string urgency = opt_string(L, 1, "urgency");
	if (urgency == "low")
		n.urgency = 0;
	else if (urgency == "critical")
		n.urgency = 2;
	else if (!urgency.empty() && urgency != "normal")
		return luaL_error(L, "urgency: low, normal or critical");
	lua_getfield(L, 1, "ms");
	lua_Integer ms = lua_isnil(L, -1) ? -1 : luaL_checkinteger(L, -1);
	lua_getfield(L, 1, "replaces");
	lua_Integer replaces = lua_isnil(L, -1) ? 0 : luaL_checkinteger(L, -1);
	lua_pop(L, 2);
	n.expire_ms = static_cast<int32_t>(std::clamp<lua_Integer>(ms, -1, 3600000));
	n.replaces = replaces > 0 ? static_cast<uint64_t>(replaces) : 0;
	std::vector<std::string> actions = opt_strings(L, 1, "actions", kMaxNoteActions);
	for (size_t i = 0; i < actions.size(); ++i)
		n.actions.emplace_back(std::to_string(i + 1), actions[i]);
	auto refuse = [L](const char *why) {
		lua_pushnil(L);
		lua_pushstring(L, why);
		return 2;
	};
	if (g->in_policy) {
		wlr_log(WLR_ERROR, "%s", "wb-script: no notification in a policy");
		return refuse("not in a policy");
	}
	if (g->server->glib == nullptr)
		return refuse("no notification daemon");
	/* At most kNoteBurst at once, then one a second. */
	double now = wb::monotonic_ms();
	g->note_tokens = std::min(kNoteBurst, g->note_tokens + (now - g->note_refilled) / 1000.0);
	g->note_refilled = now;
	if (g->note_tokens < 1) {
		wlr_log(WLR_ERROR, "wb-script: %s sends too many notifications", script.c_str());
		return refuse("too many notifications");
	}
	if (notifier().available() == wb::Notifier::Availability::No)
		return refuse("no notification daemon");
	g->note_tokens -= 1;
	NoteRefs refs;
	refs.on_action = opt_function(L, 1, "on_action");
	refs.on_closed = opt_function(L, 1, "on_closed");
	auto handle = std::make_shared<uint64_t>(0);
	int gen = generation;
	auto here = [gen] { return g != nullptr && generation == gen; };
	wb::Notifier::Callbacks cb;
	cb.sent = [handle, here, script](bool ok, const std::string &why) {
		if (ok) {
			no_daemon_logged = false;
			return;
		}
		if (!no_daemon_logged)
			wlr_log(WLR_ERROR, "wb-script: no notification daemon (%s): %s", script.c_str(),
					why.c_str());
		no_daemon_logged = true;
		if (here())
			drop_note(*handle);
	};
	cb.action = [handle, here](const std::string &key) {
		if (!here())
			return;
		auto it = g->notes.find(*handle);
		if (it == g->notes.end() || it->second.on_action == LUA_NOREF)
			return;
		int i = std::atoi(key.c_str());
		if (i < 1)
			return;  /* (not one of its actions) */
		call(it->second.on_action, [i](lua_State *L) {
			lua_pushinteger(L, i);
			return 1;
		}, "a notification's on_action");
	};
	cb.closed = [handle, here](uint32_t reason) {
		if (!here())
			return;
		auto it = g->notes.find(*handle);
		if (it == g->notes.end())
			return;
		int ref = it->second.on_closed;
		it->second.on_closed = LUA_NOREF;
		drop_note(*handle);
		if (ref != LUA_NOREF) {
			call(ref, [reason](lua_State *L) {
				lua_pushstring(L, close_reason(reason));
				return 1;
			}, "a notification's on_closed");
			release(ref);
		}
	};
	*handle = notifier().send(std::move(n), std::move(cb));
	drop_note(*handle);  /* (an update: the first's functions replaced) */
	g->notes[*handle] = refs;
	lua_pushinteger(L, static_cast<lua_Integer>(*handle));
	return 1;
}

void push_strings(lua_State *L, const std::vector<std::string> &v) {
	lua_createtable(L, static_cast<int>(v.size()), 0);
	for (size_t i = 0; i < v.size(); ++i) {
		lua_pushstring(L, v[i].c_str());
		lua_rawseti(L, -2, static_cast<int>(i + 1));
	}
}

/* wb.notify_caps(): the daemon's capabilities as last known, or nil;
 * wb.notify_caps(function): asked afresh, the function given them (nil
 * without a daemon). */
int wb_notify_caps(lua_State *L) {
	if (lua_isfunction(L, 1)) {
		if (g->server->glib == nullptr)
			return 0;
		lua_pushvalue(L, 1);
		int ref = luaL_ref(L, LUA_REGISTRYINDEX);
		int gen = generation;
		notifier().capabilities([ref, gen](std::optional<std::vector<std::string>> caps) {
			if (g == nullptr || generation != gen)
				return;  /* (the state it was for is gone, and its function) */
			call(ref, [&caps](lua_State *L) {
				if (caps)
					push_strings(L, *caps);
				else
					lua_pushnil(L);
				return 1;
			}, "wb.notify_caps's function");
			release(ref);
		});
		return 0;
	}
	if (g->server->notifier == nullptr)
		return 0;
	auto caps = g->server->notifier->last_capabilities();
	if (!caps)
		return 0;
	push_strings(L, *caps);
	return 1;
}

/* ---- agent tools ----------------------------------------------------- */

constexpr int kMaxJsonDepth = 32;
constexpr size_t kMaxJsonNodes = 10000;
constexpr size_t kMaxToolsPerScript = 64;
constexpr size_t kMaxResult = 1 << 20;

/* A Lua value as JSON: tables with keys 1..n are arrays, those with
 * string keys objects (an empty one: an object); false and why if it
 * can't be (a function, a table with both kinds of key, too deep). */
bool lua_to_json(lua_State *L, int idx, wb::json::Value &out, std::string &why, int depth = 0,
		size_t *nodes = nullptr) {
	size_t count = 0;
	if (nodes == nullptr)
		nodes = &count;
	if (++*nodes > kMaxJsonNodes) {
		why = "more than " + std::to_string(kMaxJsonNodes) + " values";
		return false;
	}
	idx = lua_absindex(L, idx);
	switch (lua_type(L, idx)) {
	case LUA_TNIL:
		out = nullptr;
		return true;
	case LUA_TBOOLEAN:
		out = static_cast<bool>(lua_toboolean(L, idx));
		return true;
	case LUA_TNUMBER: {
		double d = lua_tonumber(L, idx);
		if (d != d || d == HUGE_VAL || d == -HUGE_VAL) {
			why = "a number JSON can't hold";
			return false;
		}
		out = d;
		return true;
	}
	case LUA_TSTRING: {
		size_t len = 0;
		const char *str = lua_tolstring(L, idx, &len);
		out = std::string(str, len);
		return true;
	}
	case LUA_TTABLE:
		break;
	default:
		why = std::string("a ") + lua_typename(L, lua_type(L, idx)) + " (only tables, strings, "
				"numbers and booleans)";
		return false;
	}
	if (depth >= kMaxJsonDepth) {
		why = "tables nested more than " + std::to_string(kMaxJsonDepth) + " deep";
		return false;
	}
	size_t n = lua_rawlen(L, idx), keys = 0;
	bool strings = false;
	lua_pushnil(L);
	while (lua_next(L, idx) != 0) {
		++keys;
		if (lua_type(L, -2) == LUA_TSTRING)
			strings = true;
		else if (lua_type(L, -2) != LUA_TNUMBER) {
			lua_pop(L, 2);
			why = "a table key that's neither a string nor a number";
			return false;
		}
		lua_pop(L, 1);
	}
	if (keys > 0 && !strings && keys == n) {
		wb::json::Array a;
		for (size_t i = 1; i <= n; ++i) {
			lua_rawgeti(L, idx, static_cast<lua_Integer>(i));
			wb::json::Value v;
			bool ok = lua_to_json(L, -1, v, why, depth + 1, nodes);
			lua_pop(L, 1);
			if (!ok)
				return false;
			a.push_back(std::move(v));
		}
		out = std::move(a);
		return true;
	}
	if (keys > 0 && keys != n && !strings) {
		why = "a list with gaps (or keys other than 1, 2, ...)";
		return false;
	}
	wb::json::Object o;
	lua_pushnil(L);
	while (lua_next(L, idx) != 0) {
		if (lua_type(L, -2) != LUA_TSTRING) {
			lua_pop(L, 2);
			why = "a table with both list and named keys";
			return false;
		}
		wb::json::Value v;
		if (!lua_to_json(L, -1, v, why, depth + 1, nodes)) {
			lua_pop(L, 2);
			return false;
		}
		o[lua_tostring(L, -2)] = std::move(v);
		lua_pop(L, 1);
	}
	out = std::move(o);
	return true;
}

void push_json(lua_State *L, const wb::json::Value &v) {
	luaL_checkstack(L, 4, "deep JSON");
	if (const bool *b = v.boolean())
		lua_pushboolean(L, *b);
	else if (const double *d = v.number()) {
#if LUA_VERSION_NUM >= 503
		if (*d == static_cast<double>(static_cast<lua_Integer>(*d)) && *d > -9007199254740992.0 &&
				*d < 9007199254740992.0)
			lua_pushinteger(L, static_cast<lua_Integer>(*d));
		else
#endif
			lua_pushnumber(L, *d);
	} else if (const std::string *s = v.string())
		lua_pushlstring(L, s->data(), s->size());
	else if (const wb::json::Array *a = v.array()) {
		lua_createtable(L, static_cast<int>(a->size()), 0);
		for (size_t i = 0; i < a->size(); ++i) {
			push_json(L, (*a)[i]);
			lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
		}
	} else if (const wb::json::Object *o = v.object()) {
		lua_createtable(L, 0, static_cast<int>(o->size()));
		for (const auto &[k, val] : *o) {
			push_json(L, val);
			lua_setfield(L, -2, k.c_str());
		}
	} else
		lua_pushnil(L);  /* (null: the key's left out) */
}

/* A text a manifest line holds: one line, no control characters. */
std::string manifest_text(lua_State *L, int t, const char *key, size_t max, bool needed) {
	std::string v = string_field(L, t, key);
	if (v.empty() && needed)
		luaL_error(L, "wb.mcp_tool: %s is needed", key);
	if (v.size() > max)
		luaL_error(L, "wb.mcp_tool: %s is longer than %d bytes", key, static_cast<int>(max));
	if (std::ranges::any_of(v, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; }))
		luaL_error(L, "wb.mcp_tool: %s: one line, no control characters", key);
	return v;
}

/* wb.mcp_tool{name, title, description, sensitivity, reach, untrusted,
 * args, run}: while its script loads (what it offers is fixed then, its
 * manifest built from it). */
int wb_mcp_tool(lua_State *L) {
	luaL_checktype(L, 1, LUA_TTABLE);
	if (g->loading < 0)
		return luaL_error(L, "wb.mcp_tool: only while its script loads (not from a callback)");
	ToolScript &ts = g->tool_scripts[static_cast<size_t>(g->loading)];
	if (!ts.refused.empty())
		return luaL_error(L, "wb.mcp_tool: %s", ts.refused.c_str());
	if (ts.tools.size() >= kMaxToolsPerScript)
		return luaL_error(L, "wb.mcp_tool: at most %d tools a script", static_cast<int>(kMaxToolsPerScript));
	ScriptTool t;
	t.name = manifest_text(L, 1, "name", 40, true);
	if (!std::ranges::all_of(t.name, [](char c) {
			return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'; }) ||
			t.name.find("__") != std::string::npos)
		return luaL_error(L, "wb.mcp_tool: name %s: lowercase letters, digits, _ and - only "
				"(no __)", t.name.c_str());
	for (const ScriptTool &o : ts.tools)
		if (o.name == t.name)
			return luaL_error(L, "wb.mcp_tool: %s is offered already", t.name.c_str());
	t.title = manifest_text(L, 1, "title", 120, false);
	t.description = manifest_text(L, 1, "description", 2000, true);
	t.sensitivity = manifest_text(L, 1, "sensitivity", 16, true);
	static const std::set<std::string> kinds = {"read", "content", "act", "destroy", "exec"};
	if (!kinds.contains(t.sensitivity))
		return luaL_error(L, "wb.mcp_tool: sensitivity %s: read, content, act, destroy or exec",
				t.sensitivity.c_str());
	t.reach = manifest_text(L, 1, "reach", 16, false);
	if (t.reach.empty())
		t.reach = "local";
	if (t.reach != "local" && t.reach != "outside")
		return luaL_error(L, "wb.mcp_tool: reach %s: local or outside", t.reach.c_str());
	lua_getfield(L, 1, "untrusted");
	if (!lua_isnil(L, -1))
		t.untrusted = lua_toboolean(L, -1);
	lua_pop(L, 1);
	lua_getfield(L, 1, "args");
	if (lua_isnil(L, -1)) {
		t.schema = wb::json::Object{{"type", "object"}};
	} else {
		std::string why;
		if (!lua_istable(L, -1) || !lua_to_json(L, -1, t.schema, why))
			return luaL_error(L, "wb.mcp_tool: args: %s", lua_istable(L, -1) ? why.c_str()
					: "a table (a JSON Schema)");
		if (t.schema.object() == nullptr || t.schema.str("type") != "object")
			return luaL_error(L, "wb.mcp_tool: args: a schema of type \"object\"");
	}
	lua_pop(L, 1);
	lua_getfield(L, 1, "run");
	if (!lua_isfunction(L, -1))
		return luaL_error(L, "wb.mcp_tool: run: a function");
	t.run = luaL_ref(L, LUA_REGISTRYINDEX);
	ts.tools.push_back(std::move(t));
	return 0;
}

const ToolScript *tool_script(const std::string &provider) {
	if (g == nullptr)
		return nullptr;
	for (const ToolScript &ts : g->tool_scripts)
		if (ts.refused.empty() && script_provider_id(ts.name) == provider)
			return &ts;
	return nullptr;
}

const luaL_Reg wb_functions[] = {
	{"on", wb_on}, {"windows", wb_windows}, {"focused", wb_focused},
	{"desktop", wb_desktop}, {"outputs", wb_outputs}, {"action", wb_action},
	{"bind", wb_bind}, {"timer", wb_timer}, {"every", wb_every}, {"cancel", wb_cancel},
	{"log", wb_log}, {"spawn", wb_spawn}, {"go_to_desktop", wb_go_to_desktop},
	{"policy", wb_policy}, {"relayout", wb_relayout},
	{"menu_provider", wb_menu_provider}, {"show_menu", wb_show_menu}, {"osd", wb_osd},
	{"card", wb_card}, {"close_card", wb_close_card},
	{"notify", wb_notify}, {"notify_caps", wb_notify_caps},
	{"mcp_tool", wb_mcp_tool},
	{nullptr, nullptr},
};

/* ---- the state ---------------------------------------------------------- */

void open_lib(lua_State *L, const char *name, lua_CFunction f) {
#if LUA_VERSION_NUM >= 502
	luaL_requiref(L, name, f, 1);
	lua_pop(L, 1);
#else
	lua_pushcfunction(L, f);
	lua_pushstring(L, name);
	lua_call(L, 1, 0);
#endif
}

/* The whole standard library: a script runs as you, like your autostart
 * script (Execute runs any command anyway, so holding back io or os would
 * protect nothing). What protects the session is the time budget. */
void open_libraries(lua_State *L) {
#if LUA_VERSION_NUM >= 502
	open_lib(L, "_G", luaopen_base);
	open_lib(L, LUA_COLIBNAME, luaopen_coroutine);  /* (in LuaJIT the base has it) */
#else
	open_lib(L, "", luaopen_base);
#endif
	open_lib(L, LUA_TABLIBNAME, luaopen_table);
	open_lib(L, LUA_STRLIBNAME, luaopen_string);
	open_lib(L, LUA_MATHLIBNAME, luaopen_math);
#if LUA_VERSION_NUM >= 503
	open_lib(L, LUA_UTF8LIBNAME, luaopen_utf8);
#endif
	open_lib(L, LUA_OSLIBNAME, luaopen_os);
	open_lib(L, LUA_IOLIBNAME, luaopen_io);
	open_lib(L, LUA_LOADLIBNAME, luaopen_package);
	open_lib(L, LUA_DBLIBNAME, luaopen_debug);
#ifdef LUA_BITLIBNAME
	open_lib(L, LUA_BITLIBNAME, luaopen_bit);  /* LuaJIT */
#endif
	/* Not LuaJIT's "jit" library: opening it starts the JIT compiler, and
	 * compiled code never runs the hook that enforces the time budget (an
	 * endless loop would freeze Waybox). Its interpreter is fast enough
	 * for event handlers and layouts. */
}

int print_to_log(lua_State *L) {
	wlr_log(WLR_INFO, "wb-script: %s", concat_args(L).c_str());
	return 0;
}

/* ---- the code a script loads --------------------------------------
 * A script's tools are approved for its file and for what it loads
 * (doc/agent-tools.md, "Scripts as providers"). Lua makes code of a file
 * through loadfile, dofile, require (its Lua and C searchers) and
 * package.loadlib, so those read through here, each file's digest noted.
 * While a script loads, what it loads is its own; in a tool's run, a file
 * it didn't load then (or one changed since) is refused, and its provider
 * waits for the user's approval again. (load() of text, files read as
 * data, and other scripts in the same state aren't covered: scripts run
 * as the user; this tracks their changes, it isn't a sandbox.) */

std::string sha256_of(const char *data, size_t len) {
	wb::GCharPtr sum(g_compute_checksum_for_data(G_CHECKSUM_SHA256,
			reinterpret_cast<const guchar *>(data), len));
	return std::string("sha256:") + sum.get();
}

/* Files tools loaded in their runs, by script, kept across reloads and
 * restarts ($XDG_STATE_HOME/waybox/script-loads.json): a script loads
 * with them listed, hashed as they are then, so an approval that took
 * them in holds (else each start would drop them, and the first call
 * bring them back: two approvals each time). Which files, never trust:
 * what they hold is hashed anew each time. */
using LateLoads = std::map<std::string, std::set<std::string>>;

std::string late_loads_path() {
	const char *state = getenv("XDG_STATE_HOME");
	if (state != nullptr && state[0] == '/')
		return std::string(state) + "/waybox/script-loads.json";
	if (const char *home = getenv("HOME"); home != nullptr && home[0] == '/')
		return std::string(home) + "/.local/state/waybox/script-loads.json";
	return {};
}

LateLoads &late_loads() {
	static LateLoads loads;
	static bool read = false;
	if (!read) {
		read = true;
		std::string path = late_loads_path();
		wb::GCharPtr text;
		gsize len = 0;
		if (!path.empty() && g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
			if (auto v = wb::json::parse(std::string_view(text.get(), len)); v && v->object() != nullptr)
				for (const auto &[script, files] : *v->object())
					if (const wb::json::Array *a = files.array())
						for (const wb::json::Value &f : *a)
							if (f.string() != nullptr)
								loads[script].insert(*f.string());
	}
	return loads;
}

void save_late_loads() {
	std::string path = late_loads_path();
	if (path.empty())
		return;
	wb::json::Object o;
	for (const auto &[script, files] : late_loads()) {
		wb::json::Array a;
		for (const std::string &f : files)
			a.push_back(f);
		o[script] = std::move(a);
	}
	std::error_code ec;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
	std::string err;
	if (!wb::write_file_atomic(path, wb::json::dump(o) + "\n", &err, 0600))
		wlr_log(WLR_ERROR, "wb-script: can't keep what tools loaded: %s", err.c_str());
}

/* A script loaded: the files its tools loaded before, hashed as they are
 * now, into its list (one gone: forgotten). */
void add_late_loads(ToolScript &ts) {
	auto it = late_loads().find(ts.path);
	if (it == late_loads().end())
		return;
	bool forgot = false;
	for (auto f = it->second.begin(); f != it->second.end();) {
		wb::GCharPtr text;
		gsize len = 0;
		if (!g_file_get_contents(f->c_str(), wb::out_ptr(text), &len, nullptr)) {
			f = it->second.erase(f);
			forgot = true;
			continue;
		}
		ts.loads.try_emplace(*f, sha256_of(text.get(), len));
		++f;
	}
	if (it->second.empty())
		late_loads().erase(it);
	if (forgot)
		save_late_loads();
}

/* The scripts' providers changed (a tool's run loaded new code): the hub
 * told, once the call that did it has answered. */
void providers_changed_later() {
	if (g == nullptr || g->providers_idle != nullptr)
		return;
	g->providers_idle = wl_event_loop_add_idle(g->server->wl_event_loop, [](void *data) {
		g->providers_idle = nullptr;
		agent_compositor_providers_changed(static_cast<struct wb_server *>(data));
	}, g->server);
}

/* A file about to run as code: noted where it's collected; in a tool's
 * run, only what its script loaded as approved (anything else noted for
 * the next approval, and refused). */
bool admit(const std::string &path, const std::string &digest, std::string &why) {
	if (std::ranges::any_of(path, [](unsigned char c) { return c < 0x20 || c == 0x7f; })) {
		why = "a file whose name has control characters isn't loaded";
		return false;
	}
	if (g->running_tool >= 0) {
		ToolScript &ts = g->tool_scripts[static_cast<size_t>(g->running_tool)];
		auto it = ts.loads.find(path);
		if (it != ts.loads.end() && it->second == digest)
			return true;
		bool late = it == ts.loads.end();
		const char *how = late ? "not loaded then" : "changed since";
		ts.loads[path] = digest;
		/* (one it didn't load as it loaded: listed when it loads next, too) */
		if (late && late_loads()[ts.path].insert(path).second)
			save_late_loads();
		providers_changed_later();
		wlr_log(WLR_INFO, "wb-script %s: a tool's run loaded %s (%s): its tools wait for the "
				"user's approval again", ts.path.c_str(), path.c_str(), how);
		why = path + " isn't code these tools were approved with (" + how +
				"): they wait for the user's approval again";
		return false;
	}
	for (FileDigests &c : g->collecting)
		c[path] = digest;
	return true;
}

/* read(path): a Lua file's bytes, its digest noted; nil, why if refused. */
int code_read(lua_State *L) {
	std::string path = luaL_checkstring(L, 1);
	wb::GCharPtr text;
	gsize len = 0;
	wb::GErrorPtr err;
	if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, wb::out_ptr(err))) {
		lua_pushnil(L);
		lua_pushfstring(L, "cannot open %s: %s", path.c_str(), err->message);
		return 2;
	}
	std::string why;
	if (!admit(path, sha256_of(text.get(), len), why)) {
		lua_pushnil(L);
		lua_pushstring(L, why.c_str());
		return 2;
	}
	lua_pushlstring(L, text.get(), len);
	return 1;
}

/* note(path): a C module about to be opened, its digest noted; true, or
 * nil, why. (One that can't be read: left to its loader to fail.) */
int code_note(lua_State *L) {
	std::string path = luaL_checkstring(L, 1);
	wb::GCharPtr text;
	gsize len = 0;
	std::string why;
	if (g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr) &&
			!admit(path, sha256_of(text.get(), len), why)) {
		lua_pushnil(L);
		lua_pushstring(L, why.c_str());
		return 2;
	}
	lua_pushboolean(L, 1);
	return 1;
}

/* begin(): a module starts loading; finish(name, ok): loaded, what it
 * loaded kept as its own (for a script requiring it later, from the
 * cache). */
int code_begin(lua_State *) {
	g->collecting.emplace_back();
	return 0;
}

int code_finish(lua_State *L) {
	if (g->collecting.empty())
		return 0;
	FileDigests files = std::move(g->collecting.back());
	g->collecting.pop_back();
	if (lua_toboolean(L, 2) && lua_type(L, 1) == LUA_TSTRING)
		g->module_files[lua_tostring(L, 1)] = std::move(files);
	return 0;
}

/* cached(name): a module required again (from the cache): its files the
 * requiring script's too; true, or nil, why (in a tool's run, code it
 * wasn't approved with). */
int code_cached(lua_State *L) {
	auto it = g->module_files.find(luaL_checkstring(L, 1));
	if (it != g->module_files.end())
		for (const auto &[path, digest] : it->second) {
			std::string why;
			if (!admit(path, digest, why)) {
				lua_pushnil(L);
				lua_pushstring(L, why.c_str());
				return 2;
			}
		}
	lua_pushboolean(L, 1);
	return 1;
}

/* loadfile, dofile, require's searchers and package.loadlib, through the
 * helpers above (its arguments). Lua 5.1 to 5.4 and LuaJIT. */
constexpr const char *kLoaders = R"LUA(
local read, note, begin, finish, cached = ...
local load_, setfenv_ = loadstring or load, setfenv
local function compile(s, path, ...)
  if setfenv_ then
    local f, e = load_(s, "@" .. path)
    local env = select(2, ...)
    if f and env ~= nil then setfenv_(f, env) end
    return f, e
  end
  return load_(s, "@" .. path, ...)
end
local orig_loadfile, orig_dofile = loadfile, dofile
local function lf(path, ...)
  if path == nil then return orig_loadfile(path, ...) end
  local s, e = read(path)
  if not s then return nil, e end
  return compile(s, path, ...)
end
loadfile = lf
dofile = function(path)
  if path == nil then return orig_dofile() end
  local f, e = lf(path)
  if not f then error(e, 2) end
  return f()
end
local sep = package.config:sub(1, 1)
local function search(name, path)
  if package.searchpath then return package.searchpath(name, path) end
  local file = name:gsub("%.", sep)
  local tried = {}
  for t in path:gmatch("[^;]+") do
    local p = t:gsub("%?", function() return file end)
    local f = io.open(p, "r")
    if f then f:close() return p end
    tried[#tried + 1] = "\n\tno file '" .. p .. "'"
  end
  return nil, table.concat(tried)
end
local function failed(name, p, why)
  error("error loading module '" .. name .. "' from file '" .. p .. "': " .. tostring(why), 0)
end
local searchers = package.searchers or package.loaders
searchers[2] = function(name)
  local p, e = search(name, package.path)
  if not p then return e end
  local s, why = read(p)
  if not s then failed(name, p, why) end
  local f, ce = compile(s, p)
  if not f then failed(name, p, ce) end
  return f, p
end
local c3, c4 = searchers[3], searchers[4]
if c3 then
  searchers[3] = function(name, ...)
    local p = search(name, package.cpath)
    if p then
      local ok, why = note(p)
      if not ok then failed(name, p, why) end
    end
    return c3(name, ...)
  end
end
if c4 then
  searchers[4] = function(name, ...)
    local p = search(name:match("^[^.]*"), package.cpath)
    if p then
      local ok, why = note(p)
      if not ok then failed(name, p, why) end
    end
    return c4(name, ...)
  end
end
local loadlib = package.loadlib
package.loadlib = function(path, fn)
  local ok, why = note(path)
  if not ok then return nil, why, "open" end
  return loadlib(path, fn)
end
local require_ = require
require = function(name)
  if package.loaded[name] then
    local ok, why = cached(name)
    if not ok then error(why, 2) end
    return require_(name)
  end
  begin()
  local ok, a, b = pcall(require_, name)
  finish(name, ok)
  if not ok then error(a, 0) end
  return a, b
end
)LUA";

/* What would run on past the budget's stop with the hook off: Lua calls an
 * xpcall's message handler as the hook raises the error, and (5.4, 5.5) a
 * __gc handler, with no hooks, and a coroutine the hook's error ended has
 * none any more, for its __close handlers. And the coroutines tracked, for
 * set_hooks(). (LuaJIT has no __close, and __gc only for newproxy's, which
 * 5.4 and 5.5 don't have: taken out.) */
int budget_stopped(lua_State *L) {
	lua_pushboolean(L, g->stopped);
	return 1;
}

#if LUA_VERSION_NUM >= 504
int track_thread(lua_State *L) {
	lua_getfield(L, LUA_REGISTRYINDEX, kThreadsKey);
	lua_pushvalue(L, 1);
	lua_pushboolean(L, 1);
	lua_rawset(L, -3);
	return 0;
}

/* A __gc handler (the upvalue), called by Lua's collector: in a coroutine
 * of its own, which has the hook, under the budget. */
int run_finalizer(lua_State *L) {
	lua_settop(L, 1);
	Budget budget;
	lua_State *co = lua_newthread(L);
	lua_pushcfunction(L, track_thread);
	lua_pushvalue(L, -2);
	lua_call(L, 1, 0);
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_pushvalue(L, 1);
	lua_xmove(L, co, 2);
	bool before = g->stopped;
	int results = 0, rc = lua_resume(co, L, 1, &results);
	if (rc != LUA_OK && rc != LUA_YIELD && !before) {
		const char *msg = g->stopped ? g->stop_message.c_str() : lua_tostring(co, -1);
		wlr_log(WLR_ERROR, "wb-script error in a __gc handler: %s", msg ? msg : "(no message)");
	}
	return 0;
}

/* guard_gc(metatable): its __gc handler, if a Lua function, run as above. */
int guard_gc(lua_State *L) {
	raw_field(L, 1, "__gc");
	if (lua_isfunction(L, -1) && !lua_iscfunction(L, -1)) {
		lua_pushcclosure(L, run_finalizer, 1);
		lua_pushstring(L, "__gc");
		lua_insert(L, -2);
		lua_rawset(L, 1);
	}
	return 0;
}
#endif

constexpr const char *kGuards = R"LUA(
local stopped, track, guard_gc = ...
local xpcall_ = xpcall
xpcall = function(f, handler, ...)
  if type(handler) ~= "function" then return xpcall_(f, handler, ...) end
  return xpcall_(f, function(e)
    if stopped() then return e end
    return handler(e)
  end, ...)
end
newproxy = nil
if not track then return end
local create, resume, close = coroutine.create, coroutine.resume, coroutine.close
coroutine.create = function(f)
  local co = create(f)
  track(co)
  return co
end
-- (Lua's own closes the coroutine as it passes an error on: with the hook
-- off, if that was the budget's)
coroutine.wrap = function(f)
  local co = coroutine.create(f)
  return function(...)
    local r = table.pack(resume(co, ...))
    if r[1] then return table.unpack(r, 2, r.n) end
    if coroutine.status(co) == "dead" then close(co) end
    error(r[2], 2)
  end
end
for _, lib in ipairs({_G, debug}) do
  local set = lib.setmetatable
  lib.setmetatable = function(value, mt)
    if type(mt) == "table" then guard_gc(mt) end
    return set(value, mt)
  end
end
)LUA";

void install_guards(lua_State *L) {
#if LUA_VERSION_NUM >= 504
	lua_newtable(L);
	lua_newtable(L);
	lua_pushstring(L, "k");
	lua_setfield(L, -2, "__mode");
	lua_setmetatable(L, -2);
	lua_setfield(L, LUA_REGISTRYINDEX, kThreadsKey);
#endif
	if (luaL_loadbuffer(L, kGuards, std::strlen(kGuards), "=waybox guards") != 0) {
		wlr_log(WLR_ERROR, "wb-script: its guards: %s", lua_tostring(L, -1));
		lua_pop(L, 1);
		return;
	}
	lua_pushcfunction(L, budget_stopped);
	int n = 1;
#if LUA_VERSION_NUM >= 504
	lua_pushcfunction(L, track_thread);
	lua_pushcfunction(L, guard_gc);
	n = 3;
#endif
	if (lua_pcall(L, n, 0, 0) != 0) {
		wlr_log(WLR_ERROR, "wb-script: its guards: %s", lua_tostring(L, -1));
		lua_pop(L, 1);
	}
}

void install_loaders(lua_State *L) {
	if (luaL_loadbuffer(L, kLoaders, std::strlen(kLoaders), "=waybox loaders") != 0) {
		wlr_log(WLR_ERROR, "wb-script: its loaders: %s", lua_tostring(L, -1));
		lua_pop(L, 1);
		return;
	}
	for (lua_CFunction f : {code_read, code_note, code_begin, code_finish, code_cached})
		lua_pushcfunction(L, f);
	if (lua_pcall(L, 5, 0, 0) != 0) {
		wlr_log(WLR_ERROR, "wb-script: its loaders: %s", lua_tostring(L, -1));
		lua_pop(L, 1);
	}
}

/* A file's name as a provider's (`windows-menu.lua`: windows-menu), and
 * why it can't be one ("" if it can). */
std::string tool_script_name(const std::string &path, std::string *refused) {
	std::string base = path.substr(path.rfind('/') + 1);
	if (base.ends_with(".lua"))
		base.resize(base.size() - 4);
	bool ok = !base.empty() && base.size() <= 32 && std::ranges::all_of(base, [](char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
				c == '_' || c == '-';
	});
	if (!ok)
		*refused = "its file's name (" + base + ") can't name a provider: letters, digits, _ "
				"and - only, at most 32";
	return base;
}

void load_file(const std::string &path) {
	lua_State *L = g->L;
	/* Read once: what's digested (a provider's approval pins it) is what
	 * runs. */
	wb::GCharPtr text;
	gsize len = 0;
	wb::GErrorPtr err;
	if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, wb::out_ptr(err))) {
		wlr_log(WLR_ERROR, "wb-script %s: %s", path.c_str(), err->message);
		return;
	}
	std::string chunk = "@" + path;
	if (luaL_loadbuffer(L, text.get(), len, chunk.c_str()) != 0) {
		wlr_log(WLR_ERROR, "wb-script %s: %s", path.c_str(), lua_tostring(L, -1));
		lua_pop(L, 1);
		return;
	}
	ToolScript ts;
	ts.path = path;
	ts.name = tool_script_name(path, &ts.refused);
	ts.digest = sha256_of(text.get(), len);
	for (const ToolScript &other : g->tool_scripts)
		if (ts.refused.empty() && other.name == ts.name)
			ts.refused = "another script (" + other.path + ") has its name";
	g->tool_scripts.push_back(std::move(ts));
	g->loading = static_cast<int>(g->tool_scripts.size()) - 1;
	int ref = luaL_ref(L, LUA_REGISTRYINDEX);
	g->collecting.assign(1, {});
	call(ref, nullptr, path.c_str());
	release(ref);
	g->tool_scripts.back().loads = std::move(g->collecting.front());
	g->tool_scripts.back().loads.erase(path);  /* (its own file: ScriptDigest) */
	if (!g->tool_scripts.back().tools.empty())
		add_late_loads(g->tool_scripts.back());
	g->collecting.clear();
	g->loading = -1;
	if (g->tool_scripts.back().tools.empty())
		g->tool_scripts.pop_back();  /* (no tools: no provider) */
}

std::vector<std::string> script_paths(struct wb_server *server) {
	std::vector<std::string> out;
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	std::string config = xdg && *xdg ? xdg : std::string(home ? home : "") + "/.config";
	std::string init = config + "/waybox/init.lua";
	if (access(init.c_str(), R_OK) == 0)
		out.push_back(init);
	if (server->config != nullptr)
		for (std::string p : server->config->scripts) {
			if (p.starts_with("~/") && home)
				p = std::string(home) + p.substr(1);
			else if (!p.empty() && p[0] != '/')
				p = config + "/waybox/" + p;
			out.push_back(p);
		}
	return out;
}

void open_state(struct wb_server *server) {
	std::vector<std::string> paths = script_paths(server);
	if (paths.empty())
		return;  /* no scripts: nothing at all */
	g = new State;
	g->server = server;
	++generation;
	if (server->config != nullptr)
		g->budget_ms = server->config->script_budget_ms;
	g->L = luaL_newstate();
	if (g->L == nullptr) {
		wlr_log(WLR_ERROR, "%s", "wb-script: no Lua state");
		delete g;
		g = nullptr;
		return;
	}
	lua_State *L = g->L;
	open_libraries(L);
	lua_pushcfunction(L, print_to_log);
	lua_setglobal(L, "print");
	luaL_newmetatable(L, kWindowMeta);
	lua_pushcfunction(L, window_index);
	lua_setfield(L, -2, "__index");
	lua_pushcfunction(L, window_eq);
	lua_setfield(L, -2, "__eq");
	lua_pushcfunction(L, window_tostring);
	lua_setfield(L, -2, "__tostring");
	lua_pop(L, 1);
	lua_newtable(L);
	luaL_setfuncs(L, wb_functions, 0);
	lua_pushinteger(L, 1);
	lua_setfield(L, -2, "api_version");
	lua_setglobal(L, "wb");
	install_guards(L);
	install_loaders(L);
	lua_sethook(L, budget_hook, LUA_MASKCOUNT, kHookInstructions);
	for (const std::string &p : paths)
		load_file(p);
	wlr_log(WLR_INFO, "wb-scripts loaded: %zu file(s)", paths.size());
}

/* A leader (not reaped) that has exited: looked at, left unreaped. */
bool leader_exited(pid_t pid) {
	siginfo_t si;
	memset(&si, 0, sizeof si);
	return waitid(P_PID, static_cast<id_t>(pid), &si, WEXITED | WNOHANG | WNOWAIT) == 0 &&
			si.si_pid == pid;
}

void reap_leader(pid_t pid) {
	while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
	}
	std::erase(unreaped, pid);
}

void stop_spawned(pid_t pid) {
	if (kill(-pid, SIGTERM) != 0)
		kill(pid, SIGTERM);
	stopping.push_back({pid});
}

void close_state() {
	if (g == nullptr)
		return;
	/* The Lua state first: its __gc handlers may still start timers and
	 * programs, which go with the rest below (no actions or cards by now). */
	g->in_policy = true;
	if (g->L != nullptr)
		lua_close(g->L);
	g->L = nullptr;
	for (auto &t : g->timers)
		wl_event_source_remove(t->source);
	g->timers.clear();
	/* Its programs outlive it (a reload: the scratchpad's terminal stays),
	 * still counted against the limit until they exit; only Waybox
	 * exiting stops them (finish_scripts). Their output still read. */
	for (auto &sp : g->spawns) {
		if (!sp->fd || sp->source == nullptr)
			continue;
		wl_event_source_remove(sp->source);
		sp->source = nullptr;
		Drain d;
		d.fd = std::move(sp->fd);
		d.source = wl_event_loop_add_fd(g->server->wl_event_loop, d.fd.get(), WL_EVENT_READABLE,
				drain_readable, nullptr);
		if (d.source != nullptr)
			drains.push_back(std::move(d));  /* (otherwise closed here, with d) */
	}
	while (!g->spawns.empty())
		spawn_drop(g->spawns.front().get());
	if (g->idle != nullptr)
		wl_event_source_remove(g->idle);
	if (g->reload_idle != nullptr)
		wl_event_source_remove(g->reload_idle);
	if (g->layout_idle != nullptr)
		wl_event_source_remove(g->layout_idle);
	if (g->providers_idle != nullptr)
		wl_event_source_remove(g->providers_idle);
	/* Its cards closed, unanswered; its notifications stay up, unheard. */
	for (OpenCard &c : g->cards)
		if (c.timer != nullptr)
			wl_event_source_remove(c.timer);
	g->cards.clear();
	if (g->server->notifier != nullptr)
		for (const auto &[h, refs] : g->notes)
			g->server->notifier->forget(h);
	delete g;
	g = nullptr;
}

/* ---- events ----------------------------------------------------------- */

int dispatch(void *) {
	if (g == nullptr)
		return 0;
	g->idle = nullptr;
	std::deque<Event> events;
	events.swap(g->queue);
	for (const Event &e : events) {
		if (g == nullptr)
			break;  /* (a reload can't happen mid-dispatch, but be sure) */
		auto h = g->handlers.find(e.name);
		if (h == g->handlers.end())
			continue;
		std::vector<int> refs = h->second;  /* a handler may add or drop handlers */
		for (int ref : refs) {
			call(ref, [&e](lua_State *L) {
				if (e.name.starts_with("window.") || e.name == "bell") {
					/* A bell from no window: nil, and a table of "". */
					struct wb_toplevel *t = e.window_id.empty() ? nullptr
							: window_by_id(e.window_id);
					if (t != nullptr) {
						push_window(L, t);
					} else if (e.window_id.empty()) {
						lua_pushnil(L);
					} else {
						/* Gone: a handle that reads nil (its id kept). */
						size_t len = e.window_id.size() + 1;
						auto *ud = static_cast<char *>(lua_newuserdata(L, len));
						memcpy(ud, e.window_id.c_str(), len);
						luaL_getmetatable(L, kWindowMeta);
						lua_setmetatable(L, -2);
					}
					lua_newtable(L);
					lua_pushstring(L, e.window_id.c_str());
					lua_setfield(L, -2, "id");
					lua_pushstring(L, e.app_id.c_str());
					lua_setfield(L, -2, "app_id");
					lua_pushstring(L, e.title.c_str());
					lua_setfield(L, -2, "title");
					if (e.name == "bell") {
						lua_pushinteger(L, e.skipped);
						lua_setfield(L, -2, "skipped");
					}
					return 2;
				}
				if (e.name == "desktop.switch") {
					lua_pushinteger(L, e.desktop.number());
					return 1;
				}
				lua_pushstring(L, e.output.c_str());
				return 1;
			}, e.name.c_str());
		}
	}
	return 0;
}

void enqueue(Event e) {
	if (g == nullptr || !g->handlers.contains(e.name) || g->handlers[e.name].empty())
		return;
	g->queue.push_back(std::move(e));
	if (g->idle == nullptr)
		g->idle = wl_event_loop_add_idle(g->server->wl_event_loop,
				[](void *d) { dispatch(d); }, nullptr);
}

void schedule_reload() {
	if (g == nullptr || g->reload_idle != nullptr)
		return;
	g->reload_idle = wl_event_loop_add_idle(g->server->wl_event_loop, [](void *data) {
		auto *server = static_cast<struct wb_server *>(data);
		g->reload_idle = nullptr;
		close_state();
		open_state(server);
	}, g->server);
}

}  // namespace

void init_scripts(struct wb_server *server) {
	open_state(server);
	agent_compositor_providers_changed(server);
}

void finish_scripts(struct wb_server *) {
	/* Exiting: what scripts started, still running, ends with Waybox. */
	for (pid_t pid : unreaped)
		if (std::ranges::none_of(stopping, [pid](const Stopping &st) { return st.pid == pid; }))
			stop_spawned(pid);
	close_state();
	/* Exiting: no timer runs now. Up to 0.5 s for what was sent SIGTERM,
	 * then SIGKILL to what's left (each leader still unreaped, its group's
	 * id its own), reaped once it has exited. */
	for (int i = 0; i < 25 && !stopping.empty(); ++i) {
		scripts_reap(nullptr);
		if (!stopping.empty())
			usleep(20 * 1000);
	}
	for (Stopping &st : stopping)
		if (kill(-st.pid, SIGKILL) != 0)
			kill(st.pid, SIGKILL);
	for (int i = 0; i < 25 && !stopping.empty(); ++i) {
		std::erase_if(stopping, [](const Stopping &st) {
			if (!leader_exited(st.pid))
				return false;
			reap_leader(st.pid);
			return true;
		});
		if (!stopping.empty())
			usleep(20 * 1000);
	}
	close_drains();  /* last: close_state passes the running ones' output here */
}

void scripts_reload(struct wb_server *server) {
	if (g != nullptr && g->depth > 0) {
		g->reload_pending = true;  /* once the running script returns */
		return;
	}
	close_state();
	open_state(server);
	agent_compositor_providers_changed(server);
}

void script_window_event(struct wb_toplevel *t, const char *change) {
	if (g == nullptr || t->foreign_toplevel_handle == nullptr)
		return;
	if (strcmp(change, "new") == 0 || strcmp(change, "close") == 0)
		script_request_layout(t->server);
	static const std::unordered_map<std::string, std::string> names = {
		{"new", "window.new"}, {"close", "window.close"}, {"focus", "window.focus"},
		{"title", "window.title"},
	};
	auto n = names.find(change);
	if (n == names.end())
		return;
	Event e;
	e.name = n->second;
	e.window_id = t->foreign_toplevel_handle->identifier;
	e.app_id = view_app_id(t) ? view_app_id(t) : "";
	e.title = view_title(t) ? view_title(t) : "";
	enqueue(std::move(e));
}

void script_bell_event(struct wb_server *, struct wb_toplevel *t, int skipped) {
	if (g == nullptr)
		return;
	Event e;
	e.name = "bell";
	e.skipped = skipped;
	if (t != nullptr && t->foreign_toplevel_handle != nullptr) {
		e.window_id = t->foreign_toplevel_handle->identifier;
		e.app_id = view_app_id(t) ? view_app_id(t) : "";
		e.title = view_title(t) ? view_title(t) : "";
	}
	enqueue(std::move(e));
}

void script_desktop_event(struct wb_server *server) {
	if (g == nullptr)
		return;
	script_request_layout(server);
	Event e;
	e.name = "desktop.switch";
	e.desktop = server->current_desktop;
	enqueue(std::move(e));
}

void script_output_event(struct wb_server *server, const char *name, const char *change) {
	if (g == nullptr)
		return;
	script_request_layout(server);
	Event e;
	e.name = std::string("output.") + change;
	e.output = name;
	enqueue(std::move(e));
}

namespace {

void push_window_table(lua_State *L, const ScriptWindow &w) {
	lua_newtable(L);
	lua_pushstring(L, w.app_id.c_str());
	lua_setfield(L, -2, "app_id");
	lua_pushstring(L, w.title.c_str());
	lua_setfield(L, -2, "title");
	lua_pushstring(L, w.tag.c_str());
	lua_setfield(L, -2, "tag");
	lua_pushinteger(L, w.width);
	lua_setfield(L, -2, "width");
	lua_pushinteger(L, w.height);
	lua_setfield(L, -2, "height");
	lua_pushboolean(L, w.dialog);
	lua_setfield(L, -2, "dialog");
	lua_pushboolean(L, w.xwayland);
	lua_setfield(L, -2, "xwayland");
}

void push_rect(lua_State *L, const wb::Rect &r) {
	lua_newtable(L);
	lua_pushinteger(L, r.x);
	lua_setfield(L, -2, "x");
	lua_pushinteger(L, r.y);
	lua_setfield(L, -2, "y");
	lua_pushinteger(L, r.width);
	lua_setfield(L, -2, "width");
	lua_pushinteger(L, r.height);
	lua_setfield(L, -2, "height");
}

std::optional<int> int_field(lua_State *L, int t, const char *k) {
	lua_getfield(L, t, k);
	std::optional<int> v;
	if (lua_isnumber(L, -1))
		v = static_cast<int>(std::clamp<lua_Number>(lua_tonumber(L, -1), -100000, 100000));
	lua_pop(L, 1);
	return v;
}

std::optional<bool> bool_field(lua_State *L, int t, const char *k) {
	lua_getfield(L, t, k);
	std::optional<bool> v;
	if (lua_isboolean(L, -1))
		v = lua_toboolean(L, -1) != 0;
	lua_pop(L, 1);
	return v;
}

}  // namespace

bool script_bell(struct wb_server *, struct wb_toplevel *t, ScriptBell *out) {
	if (g == nullptr || !g->policies.contains("bell"))
		return false;
	bool got = false;
	call_policy(g->policies["bell"], [t](lua_State *L) {
		push_window(L, t);
		return 1;
	}, 1, [&](lua_State *L) {
		if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) {
			got = true;
			out->silent = true;
			return;
		}
		if (!lua_istable(L, -1))
			return;  /* nil (or anything else): rc.xml decides */
		got = true;
		int tbl = lua_gettop(L);
		for (const char *k : {"flash", "color", "duration", "count", "width"}) {
			lua_getfield(L, tbl, k);
			if (lua_type(L, -1) == LUA_TNUMBER) {
				/* 200, not "200.0" (Lua 5.1 has only doubles); out of
				 * range: clamped later. */
				double d = lua_tonumber(L, -1);
				out->over[k] = d == d ? std::to_string(static_cast<long>(
						std::clamp(d, -1e9, 1e9))) : "x";
			} else if (lua_type(L, -1) == LUA_TSTRING) {
				size_t len = 0;
				const char *v = lua_tolstring(L, -1, &len);
				out->over[k] = std::string(v, std::min<size_t>(len, 64));
			} else if (lua_type(L, -1) == LUA_TBOOLEAN && strcmp(k, "flash") == 0) {
				out->over[k] = lua_toboolean(L, -1) ? "yes" : "no";
			}
			lua_pop(L, 1);
		}
		lua_getfield(L, tbl, "command");
		if (lua_type(L, -1) == LUA_TSTRING) {
			size_t len = 0;
			const char *v = lua_tolstring(L, -1, &len);
			out->command = std::string(v, std::min<size_t>(len, 4096));
		}
		else if (lua_type(L, -1) == LUA_TBOOLEAN && !lua_toboolean(L, -1))
			out->command = "";
		lua_pop(L, 1);
	}, "the bell policy");
	return got;
}

bool script_rules(struct wb_server *, const ScriptWindow &w, wb::AppRule *out) {
	if (g == nullptr || !g->policies.contains("rules"))
		return false;
	bool got = false;
	call_policy(g->policies["rules"], [&w](lua_State *L) {
		push_window_table(L, w);
		return 1;
	}, 1, [&](lua_State *L) {
		if (!lua_istable(L, -1))
			return;
		int t = lua_gettop(L);
		got = true;
		lua_getfield(L, t, "desktop");
		if (lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "all") == 0)
			out->desktop = wb::AppRule::kAllDesktops;
		else if (lua_isnumber(L, -1) && lua_tointeger(L, -1) >= 1)
			out->desktop = wb::DesktopIndex::from_number(
					static_cast<int>(std::min<lua_Integer>(lua_tointeger(L, -1), 1000)));
		lua_pop(L, 1);
		out->maximized = bool_field(L, t, "maximized");
		out->fullscreen = bool_field(L, t, "fullscreen");
		out->iconic = bool_field(L, t, "minimized");
		out->focus = bool_field(L, t, "focus");
		out->decor = bool_field(L, t, "decor");
		out->x = int_field(L, t, "x");
		out->y = int_field(L, t, "y");
		if (auto v = int_field(L, t, "width"); v && *v >= 1)
			out->width = v;
		if (auto v = int_field(L, t, "height"); v && *v >= 1)
			out->height = v;
	}, "the rules policy");
	return got;
}

std::optional<wb::Rect> script_place(struct wb_server *, const ScriptWindow &w,
		const wb::Rect &area, const wb::Rect &proposed) {
	if (g == nullptr || !g->policies.contains("place"))
		return std::nullopt;
	std::optional<wb::Rect> placed;
	call_policy(g->policies["place"], [&](lua_State *L) {
		push_window_table(L, w);
		push_rect(L, area);
		push_rect(L, proposed);
		return 3;
	}, 1, [&](lua_State *L) {
		if (!lua_istable(L, -1))
			return;
		int t = lua_gettop(L);
		wb::Rect r = proposed;
		r.x = int_field(L, t, "x").value_or(r.x);
		r.y = int_field(L, t, "y").value_or(r.y);
		r.width = std::max(1, int_field(L, t, "width").value_or(r.width));
		r.height = std::max(1, int_field(L, t, "height").value_or(r.height));
		placed = r;
	}, "the place policy");
	return placed;
}

namespace {

/* One layout call per output, for the current desktop: the windows on it
 * that float (not maximized, fullscreen, tiled to an edge, minimized, or a
 * dialog), and its usable area. The script returns {[w.id] = {x=, y=,
 * width=, height=}}; windows it leaves out stay where they are. */
void run_layout(struct wb_server *server) {
	if (g == nullptr || !g->policies.contains("layout"))
		return;
	struct wb_output *o;
	wl_list_for_each(o, &server->outputs, link) {
		std::vector<struct wb_toplevel *> windows;
		struct wb_toplevel *t;
		wl_list_for_each(t, &server->toplevels, link) {  /* top first */
			if (!t->mapped || t->minimized || t->fullscreen || t->tiled ||
					(t->max_horz && t->max_vert) || view_parent(t) != nullptr ||
					!toplevel_on_current_desktop(t) ||
					t->foreign_toplevel_handle == nullptr ||
					get_active_output(t) != o->wlr_output)
				continue;
			windows.push_back(t);
		}
		std::ranges::reverse(windows);  /* oldest on top of the stack last */
		struct wlr_box ob;
		wlr_output_layout_get_box(server->output_layout, o->wlr_output, &ob);
		wb::Rect area{ob.x + o->usable_area.x, ob.y + o->usable_area.y,
				o->usable_area.width, o->usable_area.height};
		std::map<std::string, wb::Rect> placed;
		bool ok = call_policy(g->policies["layout"], [&](lua_State *L) {
			lua_newtable(L);
			int i = 1;
			for (struct wb_toplevel *w : windows) {
				push_window(L, w);
				lua_rawseti(L, -2, i++);
			}
			push_rect(L, area);
			lua_pushstring(L, o->wlr_output->name);
			lua_pushinteger(L, server->current_desktop.number());
			return 4;
		}, 1, [&](lua_State *L) {
			if (!lua_istable(L, -1))
				return;
			int t = lua_gettop(L);
			lua_pushnil(L);
			while (lua_next(L, t) != 0) {
				if (lua_type(L, -2) == LUA_TSTRING && lua_istable(L, -1)) {
					int e = lua_gettop(L);
					auto x = int_field(L, e, "x"), y = int_field(L, e, "y");
					auto w = int_field(L, e, "width"), h = int_field(L, e, "height");
					if (x && y && w && h && *w >= 1 && *h >= 1)
						placed[lua_tostring(L, -2)] = wb::Rect{*x, *y, *w, *h};
				}
				lua_pop(L, 1);
			}
		}, "the layout policy");
		if (!ok)
			continue;
		for (struct wb_toplevel *w : windows) {
			auto it = placed.find(w->foreign_toplevel_handle->identifier);
			if (it == placed.end())
				continue;
			const wb::Rect &r = it->second;
			w->geometry.x = r.x;
			w->geometry.y = r.y;
			if (r.width != w->geometry.width || r.height != w->geometry.height) {
				w->geometry.width = std::min(r.width, 32767);
				w->geometry.height = std::min(r.height, 32767);
				view_set_size(w, w->geometry.width, w->geometry.height);
			}
			position_toplevel(w);
		}
		wlr_log(WLR_DEBUG, "wb-layout %s: %zu of %zu window(s)", o->wlr_output->name,
				placed.size(), windows.size());
	}
}

}  // namespace

void script_request_layout(struct wb_server *server) {
	if (g == nullptr || !g->policies.contains("layout") || g->layout_idle != nullptr)
		return;
	g->layout_idle = wl_event_loop_add_idle(server->wl_event_loop, [](void *data) {
		g->layout_idle = nullptr;
		run_layout(static_cast<struct wb_server *>(data));
		wlr_log(WLR_INFO, "%s", "wb-layout done");
	}, server);
}

void scripts_reap(struct wb_server *) {
	/* A stopped program's leader: reaped once its group has ended, else
	 * held for the SIGKILL. */
	for (auto it = stopping.begin(); it != stopping.end();) {
		if (leader_exited(it->pid) && !wb::group_has_others(it->pid, it->pid)) {
			reap_leader(it->pid);
			it = stopping.erase(it);
		} else {
			++it;
		}
	}
	/* Those that ended off the list first: their callbacks, below, may
	 * start others (wb.spawn), which go on it. */
	std::vector<std::pair<pid_t, int>> ended;
	std::erase_if(unreaped, [&ended](pid_t pid) {
		int status = 0;
		if (std::ranges::any_of(stopping, [pid](const Stopping &st) { return st.pid == pid; }) ||
				waitpid(pid, &status, WNOHANG) != pid)
			return false;
		ended.emplace_back(pid, status);
		return true;
	});
	for (auto [pid, status] : ended) {
		if (g == nullptr)
			return;
		auto s = std::ranges::find(g->spawns, pid, [](const auto &p) { return p->pid; });
		if (s == g->spawns.end())
			continue;
		Spawn *sp = s->get();
		sp->exited = true;
		sp->status = status;
		if (sp->eof) {
			spawn_finish(sp);
			continue;
		}
		/* Its output is still open (a program it started holds it): what
		 * came so far, after a moment. */
		sp->grace = wl_event_loop_add_timer(g->server->wl_event_loop, [](void *d) {
			auto *sp = static_cast<Spawn *>(d);
			wl_event_source_remove(sp->grace);
			sp->grace = nullptr;
			spawn_finish(sp);
			return 0;
		}, sp);
		if (sp->grace != nullptr)
			wl_event_source_timer_update(sp->grace, 500);
		else
			spawn_finish(sp);
	}
}

bool script_card_has_keys() {
	return g != nullptr && std::ranges::any_of(g->cards, [](const OpenCard &c) {
		return c.card->has_keys();
	});
}

void script_card_release_keys() {
	if (g != nullptr)
		card_keys_to(0);
}

bool script_card_key(struct wb_server *, uint32_t sym, uint32_t modifiers) {
	if (g == nullptr)
		return false;
	auto it = std::ranges::find_if(g->cards, [](const OpenCard &c) { return c.card->has_keys(); });
	if (it == g->cards.end())
		return false;
	bool plain = !(modifiers & (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO));
	int id = it->id;
	wb::ScriptCard::Result r = it->card->on_key(sym, plain);
	if (r.answer >= 0)
		card_finish(id, r.answer);
	return r.taken;
}

bool script_card_pointer(struct wb_server *, bool pressed, double x, double y) {
	if (g == nullptr)
		return false;
	if (!pressed) {
		bool taken = g->card_press;
		g->card_press = false;
		return taken;
	}
	auto it = std::ranges::find_if(g->cards.rbegin(), g->cards.rend(),
			[x, y](const OpenCard &c) { return c.card->contains(x, y); });
	if (it == g->cards.rend()) {
		g->card_press = false;
		card_keys_to(0);
		return false;
	}
	g->card_press = true;
	/* (clicked: on top, with the keyboard; a consent card still above) */
	auto fwd = std::prev(it.base());
	std::rotate(fwd, std::next(fwd), g->cards.end());
	OpenCard &c = g->cards.back();
	int id = c.id;
	c.card->raise();
	ask_raise();
	card_keys_to(id);
	wb::ScriptCard::Result r = c.card->on_press(x, y);
	if (r.answer >= 0)
		card_finish(id, r.answer);
	return true;
}

void script_card_motion(struct wb_server *, double x, double y) {
	if (g == nullptr || g->cards.empty())
		return;
	auto top = std::ranges::find_if(g->cards.rbegin(), g->cards.rend(),
			[x, y](const OpenCard &c) { return c.card->contains(x, y); });
	for (auto it = g->cards.rbegin(); it != g->cards.rend(); ++it)
		if (it == top)
			it->card->on_motion(x, y);
		else
			it->card->on_motion(-1e9, -1e9);
}

bool script_key_binding(struct wb_server *, uint32_t sym, uint32_t modifiers) {
	if (g == nullptr || g->bindings.empty())
		return false;
	std::vector<wb::KeyBinding> tree;
	for (const Binding &b : g->bindings) {
		wb::KeyBinding k;
		k.sym = b.sym;
		k.modifiers = b.modifiers;
		k.actions.push_back(wb::Action{wb::ActionType::Execute});  /* a leaf: fires */
		tree.push_back(std::move(k));
	}
	wb::ChainStep step = wb::chain_step(tree, sym, modifiers);
	if (step.outcome != wb::ChainOutcome::Fire || step.node == nullptr)
		return false;
	int ref = g->bindings[static_cast<size_t>(step.node - tree.data())].ref;
	call(ref, [](lua_State *L) {
		push_window(L, first_toplevel(g->server));
		return 1;
	}, "a key binding");
	return true;
}

std::unique_ptr<wb::MenuFile> script_build_menu(struct wb_server *, const std::string &id) {
	if (g == nullptr)
		return nullptr;
	auto p = g->menu_providers.find(id);
	if (p == g->menu_providers.end())
		return nullptr;
	auto file = std::make_unique<wb::MenuFile>();
	wb::Menu menu;
	menu.id = id;
	int serial = 1;
	/* As a policy: it decides what's in the menu, it doesn't act. */
	bool ok = call_policy(p->second, nullptr, 1, [&](lua_State *L) {
		int t = lua_gettop(L);
		if (!lua_istable(L, t))
			return;
		menu.label = string_field(L, t, "label");
		build_items(L, t, menu, *file, serial, 0);
	}, "a menu provider");
	if (!ok)
		note_only(menu, "(script menu failed)");
	else if (menu.items.empty())
		note_only(menu, "(empty)");
	file->menus.push_back(std::move(menu));
	return file;
}

bool script_has_menu(const std::string &id) {
	return g != nullptr && g->menu_providers.contains(id);
}

std::string script_menu_label(struct wb_server *, const std::string &id) {
	if (g == nullptr)
		return "";
	auto it = g->menu_labels.find(id);
	return it != g->menu_labels.end() ? it->second : "";
}

void script_menu_call(struct wb_server *server, int callback) {
	if (g == nullptr || session_locked(server))
		return;
	auto it = g->menu_callbacks.find(callback);
	if (it == g->menu_callbacks.end())
		return;
	call(it->second, [server](lua_State *L) {
		push_window(L, first_toplevel(server));
		return 1;
	}, "a menu entry");
}

void script_menu_reset(struct wb_server *) {
	if (g == nullptr || g->L == nullptr)
		return;
	for (const auto &[id, ref] : g->menu_callbacks)
		release(ref);
	g->menu_callbacks.clear();
}

/* ---- agent tools: the compositor's side ------------------------------- */

std::string script_provider_id(const std::string &script) {
	return std::string(kCompositorProviderId) + ".script." + script;
}

std::vector<ScriptToolProvider> script_tool_providers() {
	std::vector<ScriptToolProvider> out;
	if (g == nullptr)
		return out;
	for (const ToolScript &ts : g->tool_scripts) {
		if (!ts.refused.empty())
			continue;
		/* The hub's manifest format (doc/agent-tools.md, "The manifest"):
		 * what the user approves, the file's digest in it. */
		wb::GCharPtr file(g_path_get_basename(ts.path.c_str()));
		std::string m = "[Provider]\nVersion=1\nId=" + script_provider_id(ts.name) +
				"\nName=" + ts.name + "\nMode=hosted\nScript=" + ts.path + "\nScriptDigest=" +
				ts.digest + "\nDescription=Tools from the Lua script " + file.get() + "\n";
		/* (the code it loaded: "digest path" each, pinned with it) */
		if (!ts.loads.empty()) {
			m += "\n[Loads]\n";
			int n = 0;
			for (const auto &[path, digest] : ts.loads)
				m += "File" + std::to_string(++n) + "=" + digest + " " + path + "\n";
		}
		for (const ScriptTool &t : ts.tools) {
			m += "\n[Tool " + t.name + "]\n";
			if (!t.title.empty())
				m += "Title=" + t.title + "\n";
			m += "Sensitivity=" + t.sensitivity + "\nReach=" + t.reach + "\nUntrusted=" +
					(t.untrusted ? "yes" : "no") + "\nDescription=" + t.description + "\n";
		}
		out.push_back({script_provider_id(ts.name), std::move(m)});
	}
	return out;
}

wb::json::Array script_tool_list(const std::string &provider) {
	wb::json::Array out;
	if (const ToolScript *ts = tool_script(provider))
		for (const ScriptTool &t : ts->tools)
			out.push_back(wb::json::Object{{"name", t.name}, {"description", t.description},
					{"inputSchema", t.schema}});
	return out;
}

namespace {

wb::json::Object tool_error(const std::string &why) {
	return wb::json::Object{
		{"content", wb::json::Array{wb::json::Object{{"type", "text"}, {"text", why}}}},
		{"isError", true},
	};
}

}  // namespace

std::optional<wb::json::Object> script_tool_call(const std::string &provider, const std::string &tool,
		const wb::json::Object &args) {
	const ToolScript *ts = tool_script(provider);
	if (ts == nullptr)
		return std::nullopt;
	auto it = std::ranges::find(ts->tools, tool, &ScriptTool::name);
	if (it == ts->tools.end())
		return std::nullopt;
	/* (the hub checked them against the schema too: checked here as well,
	 * what the script is handed) */
	if (auto why = wb::agent::schema_mismatch(it->schema, wb::json::Value(args)))
		return tool_error("its arguments don't fit its schema: " + *why);
	if (session_locked(g->server))
		return tool_error("not while the screen is locked");
	std::string what = "tool " + tool + " (" + ts->path + ")";
	wb::json::Value result;
	std::string failed, why;
	bool converted = true;
	/* (what its run loads: only the code it was approved with) */
	int running = std::exchange(g->running_tool, static_cast<int>(ts - g->tool_scripts.data()));
	bool ok = call_results(it->run, [&args](lua_State *L) {
		push_json(L, wb::json::Value(args));
		return 1;
	}, 2, [&](lua_State *L) {
		/* (nil, "why"): it failed, and says why */
		if (lua_isnil(L, -2) && lua_type(L, -1) == LUA_TSTRING) {
			failed = lua_tostring(L, -1);
			return;
		}
		converted = lua_to_json(L, -2, result, why);
	}, what.c_str(), false, &failed);
	g->running_tool = running;
	if (!ok)
		return tool_error(failed == "turned off" ? tool + " is turned off: it kept running past "
				"its time budget" : tool + " failed: " + failed);
	if (!failed.empty())
		return tool_error(failed);
	if (!converted)
		return tool_error(tool + " returned what JSON can't hold: " + why);
	std::string text = result.string() != nullptr ? *result.string()
			: result.is_null() ? std::string() : wb::json::dump(result);
	if (text.size() > kMaxResult)
		return tool_error(tool + "'s result is longer than " + std::to_string(kMaxResult) + " bytes");
	wb::json::Object out{
		{"content", text.empty() ? wb::json::Array{}
				: wb::json::Array{wb::json::Object{{"type", "text"}, {"text", text}}}},
	};
	if (result.object() != nullptr)
		out["structuredContent"] = result;
	return out;
}

std::optional<std::string> script_mcp_policy(const std::string &provider, const std::string &tool,
		const wb::json::Object &args) {
	if (g == nullptr)
		return std::nullopt;
	auto p = g->policies.find("mcp");
	if (p == g->policies.end())
		return std::nullopt;
	std::optional<std::string> refused;
	call_policy(p->second, [&](lua_State *L) {
		lua_newtable(L);
		lua_pushstring(L, provider.c_str());
		lua_setfield(L, -2, "provider");
		lua_pushstring(L, tool.c_str());
		lua_setfield(L, -2, "tool");
		push_json(L, wb::json::Value(args));
		lua_setfield(L, -2, "arguments");
		return 1;
	}, 1, [&](lua_State *L) {
		/* false, or a string (why): refused; anything else allows it */
		if (lua_type(L, -1) == LUA_TSTRING)
			refused = std::string("a script's policy refused it: ") + lua_tostring(L, -1);
		else if (lua_type(L, -1) == LUA_TBOOLEAN && !lua_toboolean(L, -1))
			refused = "a script's policy refused it";
	}, "the mcp policy");
	return refused;
}

#else  /* no Lua */

void init_scripts(struct wb_server *server) {
	if (server->config != nullptr && !server->config->scripts.empty())
		wlr_log(WLR_ERROR, "%s", "<scripts> set, but Waybox was built without Lua");
}
void finish_scripts(struct wb_server *) {}
void scripts_reap(struct wb_server *) {}
bool script_rules(struct wb_server *, const ScriptWindow &, wb::AppRule *) { return false; }
bool script_bell(struct wb_server *, struct wb_toplevel *, ScriptBell *) { return false; }
void script_bell_event(struct wb_server *, struct wb_toplevel *, int) {}
std::optional<wb::Rect> script_place(struct wb_server *, const ScriptWindow &, const wb::Rect &,
		const wb::Rect &) { return std::nullopt; }
void script_request_layout(struct wb_server *) {}
void scripts_reload(struct wb_server *) {}
void script_window_event(struct wb_toplevel *, const char *) {}
void script_desktop_event(struct wb_server *) {}
void script_output_event(struct wb_server *, const char *, const char *) {}
bool script_key_binding(struct wb_server *, uint32_t, uint32_t) { return false; }
bool script_card_key(struct wb_server *, uint32_t, uint32_t) { return false; }
bool script_card_has_keys() { return false; }
void script_card_release_keys() {}
bool script_card_pointer(struct wb_server *, bool, double, double) { return false; }
void script_card_motion(struct wb_server *, double, double) {}
std::unique_ptr<wb::MenuFile> script_build_menu(struct wb_server *, const std::string &) {
	return nullptr;
}
bool script_has_menu(const std::string &) {
	return false;
}

std::string script_menu_label(struct wb_server *, const std::string &) { return ""; }
void script_menu_call(struct wb_server *, int) {}
void script_menu_reset(struct wb_server *) {}
std::string script_provider_id(const std::string &script) {
	return std::string(kCompositorProviderId) + ".script." + script;
}
std::vector<ScriptToolProvider> script_tool_providers() { return {}; }
wb::json::Array script_tool_list(const std::string &) { return {}; }
std::optional<wb::json::Object> script_tool_call(const std::string &, const std::string &,
		const wb::json::Object &) { return std::nullopt; }
std::optional<std::string> script_mcp_policy(const std::string &, const std::string &,
		const wb::json::Object &) { return std::nullopt; }

#endif
