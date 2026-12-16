/*
 * The compositor's own agent tools (agent_tools_provider.hpp).
 */
#include "waybox/private_windows.hpp"
#include "waybox/agent_tools_provider.hpp"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <time.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <optional>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../agent/mcp_agent.hpp"
#include "config.h"
#include "waybox/action.hpp"
#include "waybox/agent_compositor.hpp"
#include "waybox/atomic_file.hpp"
#include "waybox/ask_card.hpp"
#include "waybox/session_lock.h"
#include "waybox/proc_info.hpp"
#include "ipc.h"
#include "version.h"
#include "waybox/output.h"
#include "waybox/server.h"
#include "waybox/xdg_shell.h"
#include "script.h"

using wb::json::Array;
using wb::json::Object;
using wb::json::Value;

namespace {

/* What the hub may send at once (its MaxFrame). */
constexpr size_t kMaxFrame = 4 * 1024 * 1024;

/* A tool's run: its result, or "" and an error in `error` (a bad
 * argument: the call's error, not a result). */
struct Tool {
	const char *description;  /* (the hub gives agents the manifest's) */
	Object input;             /* its arguments' schema's properties */
	std::vector<std::string> required;
	std::function<Object(struct wb_server *, const Object &, std::string *)> run;
	/* Or answered later: `done` with the result, or an error (not empty),
	 * once; from the event loop. */
	using Done = std::function<void(Object result, std::string error)>;
	std::function<void(struct wb_server *, const Object &, Done)> run_later = {};
};

/* Answers given later go out through the provider (set while it runs). */
struct AgentToolsProvider *g_provider = nullptr;
void deliver_later();
wb::agent::McpServer &provider_mcp();

struct wb_toplevel *window_by_id(struct wb_server *server, const std::string &id) {
	return toplevel_by_id(server, id);
}

/* CPU time at the last look, by process: use since then shows what it's
 * doing now (spinning, or blocked). */
std::unordered_map<pid_t, std::pair<double, double>> &last_looks() {
	static std::unordered_map<pid_t, std::pair<double, double>> m;  /* pid → (when, cpu seconds) */
	return m;
}

double now_seconds() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

/* Whether a window answers, as last checked: true, false, or null (not
 * checked yet, a check under way, or an X11 window); and how long ago, in
 * seconds, when it was. */
void put_answers(Object &w, struct wb_toplevel *t) {
	using P = wb_toplevel::Ping;
	w["answers"] = t->ping == P::Answers ? Value(true) : t->ping == P::NotResponding ? Value(false)
			: Value();
	if (t->ping == P::Answers || t->ping == P::NotResponding)
		w["answers_checked_s"] = std::round((toplevel_ping_now_ms() - t->ping_settled_ms) / 100.0) / 10.0;
}

/* How stale a window's answer may be before list_windows checks it again
 * (the result shows on a later call). */
constexpr double kRecheckMs = 10000;

/* check_window: a ping now (or the one out), answered once it settles:
 * looked at every kCheckPollMs, up to the ping's own timeout and a bit. */
constexpr int kCheckPollMs = 40;
constexpr double kCheckGiveUpMs = 4000;

struct Check {
	std::string window;
	double since;
	Tool::Done done;
};
std::vector<Check> g_checks;
struct wl_event_source *g_check_timer = nullptr;

int check_poll(void *data) {
	auto *server = static_cast<struct wb_server *>(data);
	double now = toplevel_ping_now_ms();
	std::vector<Check> pending;
	for (Check &c : std::exchange(g_checks, {})) {
		struct wb_toplevel *t = window_by_id(server, c.window);
		if (t == nullptr) {
			c.done({}, "the window closed while it was checked");
		} else if (t->ping == wb_toplevel::Ping::Waiting && now - c.since < kCheckGiveUpMs) {
			pending.push_back(std::move(c));
		} else {
			Object r{{"window", c.window}};
			put_answers(r, t);
			r["ms"] = std::round(now - c.since);
			c.done(std::move(r), {});
		}
	}
	for (Check &c : pending)
		g_checks.push_back(std::move(c));
	if (!g_checks.empty())
		wl_event_source_timer_update(g_check_timer, kCheckPollMs);
	return 0;
}

void check_window(struct wb_server *server, const std::string &id, Tool::Done done) {
	struct wb_toplevel *t = window_by_id(server, id);
	if (t == nullptr) {
		done({}, "no such window (its id, from list_windows)");
		return;
	}
	toplevel_ping(t);
	if (t->ping != wb_toplevel::Ping::Waiting) {
		/* (an X11 window that takes no ping, _NET_WM_PING) */
		done({}, "this X11 window takes no ping: whether it answers can't be checked");
		return;
	}
	g_checks.push_back({id, toplevel_ping_now_ms(), std::move(done)});
	if (g_check_timer == nullptr)
		g_check_timer = wl_event_loop_add_timer(wl_display_get_event_loop(server->wl_display),
				check_poll, server);
	wl_event_source_timer_update(g_check_timer, kCheckPollMs);
}

Object window_process(struct wb_server *server, const Object &args, std::string *error) {
	const Value *id = args.count("window") ? &args.at("window") : nullptr;
	struct wb_toplevel *t = id != nullptr && id->string() ? window_by_id(server, *id->string()) : nullptr;
	if (t == nullptr) {
		*error = "no such window (its id, from list_windows)";
		return {};
	}
	Object out{{"window", *id->string()}};
	put_answers(out, t);
	uid_t uid = 0;
	pid_t pid = view_pid(t, &uid);
	if (pid <= 0) {
		/* (an X11 window's process is only its own say: not taken) */
		out["process"] = Value();
		out["why"] = t->kind == wb_view_kind::Xwayland ? "an X11 window: its process isn't known for certain"
				: "its process isn't known";
		return out;
	}
	wb::ProcInfo p = wb::proc_info(pid);
	if (!p.found) {
		out["process"] = Value();
		out["why"] = "its process isn't readable here";
		return out;
	}
	Object proc{{"pid", static_cast<double>(p.pid)}, {"name", p.name}, {"state", p.state},
			{"cpu_seconds", p.cpu_seconds}, {"threads", static_cast<double>(p.threads)}};
	if (!p.waiting_on.empty())
		proc["waiting_on"] = p.waiting_on;
	double now = now_seconds();
	auto &looks = last_looks();
	if (auto it = looks.find(pid); it != looks.end() && now > it->second.first)
		proc["cpu_percent_since_last_look"] =
				100.0 * (p.cpu_seconds - it->second.second) / (now - it->second.first);
	looks[pid] = {now, p.cpu_seconds};
	if (looks.size() > 256)
		looks.erase(looks.begin());
	Array children;
	for (const wb::ProcChild &c : p.children)
		children.push_back(Object{{"pid", static_cast<double>(c.pid)}, {"name", c.name},
				{"state", c.state}});
	proc["children"] = children;
	out["process"] = proc;
	return out;
}

Object windows(struct wb_server *server, bool titles) {
	Array list;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		if (!t->mapped)
			continue;
		Object w = *ipc_window_json(t).object();
		if (titles) {
			/* A private window's title is withheld (a password manager's
			 * often names its database): said so, not left out silently. */
			if (wb::window_is_private(server, t))
				list.push_back(Object{{"id", w["id"]}, {"title", nullptr}, {"private", true}});
			else
				list.push_back(Object{{"id", w["id"]}, {"title", w["title"]}});
			continue;
		}
		w.erase("title");
		uid_t uid = 0;
		pid_t pid = view_pid(t, &uid);
		w["pid"] = pid > 0 ? Value(static_cast<double>(pid)) : Value();
		put_answers(w, t);
		/* Checked again, for a later call, once its answer is stale. */
		if (t->ping != wb_toplevel::Ping::Waiting &&
				(t->ping == wb_toplevel::Ping::Unknown ||
				toplevel_ping_now_ms() - t->ping_settled_ms > kRecheckMs))
			toplevel_ping(t);
		list.push_back(std::move(w));
	}
	return Object{{"windows", list}};
}

/* A string, integer or boolean property, for a tool's schema. */
Object prop(const char *type, const char *description) {
	return Object{{"type", type}, {"description", description}};
}

/* An rc.xml action on a window, as a key binding would run it. */
void run_on(struct wb_server *server, struct wb_toplevel *t, const char *name,
		std::map<std::string, std::string> args = {}) {
	auto action = wb::make_action(name, "");
	if (!action)
		return;
	for (auto &[k, v] : args)
		action->set_option(k, v);
	server->action_window = t;
	wb::run_action(*action, server);
	server->action_window = nullptr;
}

/* The window an act tool names, or why not. */
struct wb_toplevel *target(struct wb_server *server, const Object &args, std::string *error) {
	struct wb_toplevel *t = window_by_id(server, *args.at("window").string());
	if (t == nullptr)
		*error = "no such window (its id, from list_windows)";
	else if (session_locked(server))
		*error = "the screen is locked";
	return t;
}

/* write_config: the user's rc.xml replaced, as wbconf saves it (the old
 * one kept as rc.xml.bak), checked first as Reconfigure would read it,
 * then Reconfigure. The hub showed the user the change (Replaces=) and
 * refused the call if the file changed since. A symlink's file is
 * written, the link kept. */
Object write_config(struct wb_server *server, const Object &args, std::string *error) {
	const std::string &text = *args.at("rc_xml").string();
	std::string why;
	std::string path = agent_rc_file(server, &why);
	if (path.empty()) {
		*error = "not written: " + why;
		return {};
	}
	std::string problem;
	if (!check_config_text(text, &problem)) {
		*error = "not written: it wouldn't load: " + problem;
		return {};
	}
	std::error_code ec;
	std::filesystem::path target = path;
	if (std::filesystem::is_symlink(target, ec)) {
		target = std::filesystem::canonical(target, ec);
		if (ec) {
			*error = "not written: " + path + " is a link to nothing that exists";
			return {};
		}
	}
	Object out{{"file", path}};
	std::optional<mode_t> mode;
	if (auto old = wb::read_regular_file(target.string(), 16 * 1024 * 1024)) {
		struct stat st;
		if (stat(target.c_str(), &st) == 0)
			mode = st.st_mode & 07777;
		std::string err;
		if (!wb::write_file_atomic(path + ".bak", *old, &err, mode)) {
			*error = "not written: the old one couldn't be kept as rc.xml.bak: " + err;
			return {};
		}
		out["backup"] = path + ".bak";
	} else if (std::filesystem::exists(target, ec)) {
		*error = "not written: " + target.string() + " isn't a file Waybox replaces";
		return {};
	}
	std::filesystem::create_directories(target.parent_path(), ec);
	std::string err;
	if (!wb::write_file_atomic(target.string(), text, &err, mode)) {
		*error = "not written: " + err;
		return {};
	}
	wlr_log(WLR_INFO, "wb-agents wrote %s (an agent's)", path.c_str());
	/* (it's what's read from now on, where the session script chose
	 * another for want of one; then Reconfigure, after this call's
	 * answer: it may restart the agent tools themselves) */
	if (server->config_file == nullptr)
		setenv("WB_RC_XML", path.c_str(), 1);
	wb_main_timer_add(server, std::chrono::milliseconds(1), [server] { wb_reconfigure(server); });
	out["reconfigure"] = true;
	return out;
}

/* run_command: a command run as Execute runs it, in a process group of
 * its own the stop key ends. */
Object run_command(struct wb_server *server, const Object &args, std::string *error) {
	const std::string &command = *args.at("command").string();
	if (command.find_first_not_of(" \t\n") == std::string::npos) {
		*error = "an empty command";
		return {};
	}
	if (session_locked(server)) {
		*error = "the screen is locked";
		return {};
	}
	pid_t pid = agent_compositor_run_command(server, command);
	if (pid <= 0) {
		*error = "not run: the assistants are stopped, or no process could be started";
		return {};
	}
	return Object{{"pid", static_cast<double>(pid)}};
}

/* run_action: an rc.xml action by name, its options as rc.xml's elements
 * (strings), on a window if one is named; Execute as run_command. */
Object run_rc_action(struct wb_server *server, const Object &args, std::string *error) {
	const std::string &name = *args.at("action").string();
	const wb::ActionSpec *spec = wb::action_spec_from_name(name);
	auto action = spec != nullptr ? wb::make_action(name, "") : std::nullopt;
	if (!action) {
		*error = "no such action: " + name + " (rc.xml's names: Execute, Reconfigure, GoToDesktop…)";
		return {};
	}
	if (auto it = args.find("options"); it != args.end()) {
		const Object *opts = it->second.object();
		for (const auto &[k, v] : opts != nullptr ? *opts : Object{}) {
			if (v.string() == nullptr) {
				*error = "option " + k + ": a string, as in rc.xml";
				return {};
			}
			if (!action->set_option(k, *v.string())) {
				*error = name + " doesn't take the option " + k;
				return {};
			}
		}
	}
	struct wb_toplevel *t = nullptr;
	if (args.contains("window")) {
		t = target(server, args, error);
		if (t == nullptr)
			return {};
	}
	if (action->type == wb::ActionType::Execute) {
		const auto *o = action->get_if<wb::CommandOptions>();
		Object a{{"command", o != nullptr ? o->command : std::string()}};
		return run_command(server, a, error);
	}
	/* (as a key binding runs it; Reconfigure and the like after this
	 * call's answer, as they may restart the agent tools themselves) */
	std::string id = t != nullptr ? *args.at("window").string() : std::string();
	wb_main_timer_add(server, std::chrono::milliseconds(1), [server, a = *action, id] {
		struct wb_toplevel *w = id.empty() ? nullptr : window_by_id(server, id);
		if (!id.empty() && w == nullptr)
			return;
		server->action_window = w;
		wb::run_action(a, server);
		server->action_window = nullptr;
	});
	return Object{{"action", name}};
}

/* Geometry needs the window shown (on the current desktop, not
 * minimized), as Waybox's own geometry actions do: else an honest error,
 * never a silent nothing. */
bool shown(struct wb_toplevel *t, std::string *error) {
	if (t->scene_tree != nullptr && t->scene_tree->node.enabled)
		return true;
	*error = t->minimized ? "the window is minimized: focus it first"
			: "the window isn't on the desktop shown (focus it, or switch to its desktop, first)";
	return false;
}

/* The focus guard: an agent's tool never moves the keyboard's focus while
 * the user is typing or clicking (a key or a button pressed this
 * recently): their keys would land in another window. */
constexpr double kTypingMs = 1500;

bool typing(struct wb_server *server) {
	return wb::ask_now_ms() - server->pressed_ms < kTypingMs;
}

constexpr const char *kTypingError =
		"the user is typing: this would move their keyboard focus, so it wasn't done (try again "
		"once they pause)";

struct wb_toplevel *focused_toplevel(struct wb_server *server) {
	struct wlr_surface *f = server->seat->seat->keyboard_state.focused_surface;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link)
		if (t->mapped && f != nullptr && view_surface(t) == f)
			return t;
	return nullptr;
}

/* A window as an act tool's result shows it: its state now, no title. */
Object after(struct wb_toplevel *t) {
	Object w = *ipc_window_json(t).object();
	w.erase("title");
	return Object{{"window", w}};
}

/* A JSON number that's a whole number in range: checked as a double,
 * before any conversion (one past an integer type's range is undefined). */
constexpr double kMaxWhole = 1e6;

bool whole_number(const Value &v) {
	const double *n = v.number();
	return n != nullptr && std::isfinite(*n) && std::trunc(*n) == *n && std::fabs(*n) <= kMaxWhole;
}

int whole(const Value &v) {
	return static_cast<int>(std::clamp(*v.number(), -1e6, 1e6));
}

/* kill_window: as Waybox's Kill, its program asked to end (SIGTERM);
 * forced (SIGKILL) only within kKillForceMs of that, for the same
 * process. Only a Wayland window's: an X11 window's process id is the
 * program's own claim, so a wrong one could name another program. */
constexpr double kKillForceMs = 5000;

std::unordered_map<pid_t, double> &asked_to_end() {
	static std::unordered_map<pid_t, double> m;  /* pid → when SIGTERM went */
	return m;
}

/* The windows a process has, by id. */
std::vector<struct wb_toplevel *> windows_of(struct wb_server *server, pid_t pid) {
	std::vector<struct wb_toplevel *> out;
	struct wb_toplevel *t;
	wl_list_for_each(t, &server->toplevels, link) {
		uid_t uid = 0;
		if (t->mapped && t->kind == wb_view_kind::Xdg && view_pid(t, &uid) == pid)
			out.push_back(t);
	}
	return out;
}

Object kill_window(struct wb_server *server, const Object &args, std::string *error) {
	struct wb_toplevel *t = target(server, args, error);
	if (t == nullptr)
		return {};
	if (t->kind != wb_view_kind::Xdg) {
		*error = "an X11 window: its process id is the program's own claim, so Waybox doesn't "
				"signal it (close_window asks it to close)";
		return {};
	}
	uid_t uid = 0;
	pid_t pid = view_pid(t, &uid);
	if (pid <= 1 || pid == getpid() || uid != getuid()) {
		*error = "its process isn't one of the user's programs Waybox may end";
		return {};
	}
	bool force = args.count("force") && *args.at("force").boolean();
	double now = toplevel_ping_now_ms();
	auto &asked = asked_to_end();
	std::erase_if(asked, [now](const auto &e) { return now - e.second > kKillForceMs; });
	if (force && !asked.contains(pid)) {
		*error = "force only within " + std::to_string(static_cast<int>(kKillForceMs / 1000)) +
				" seconds of a first call that asked the program to end (without force)";
		return {};
	}
	Array ids;
	for (struct wb_toplevel *w : windows_of(server, pid))
		if (w->foreign_toplevel_handle != nullptr)
			ids.push_back(std::string(w->foreign_toplevel_handle->identifier));
	if (kill(pid, force ? SIGKILL : SIGTERM) != 0) {
		*error = std::string("the signal wasn't sent: ") + strerror(errno);
		return {};
	}
	wlr_log(WLR_INFO, "wb-kill %d %s (an agent's)", pid, force ? "KILL" : "TERM");
	if (force)
		asked.erase(pid);
	else
		asked[pid] = now;
	return Object{{"pid", static_cast<double>(pid)}, {"signal", force ? "SIGKILL" : "SIGTERM"},
			{"windows", ids}};
}

const std::map<std::string, Tool> &tools() {
	static const std::map<std::string, Tool> t = {
		{"list_windows", {"The open windows, without their titles.",
				{}, {}, [](struct wb_server *s, const Object &, std::string *) { return windows(s, false); }}},
		{"window_titles", {"Each open window's id and title.",
				{}, {}, [](struct wb_server *s, const Object &, std::string *) { return windows(s, true); }}},
		{"list_desktops", {"The desktops and which each monitor shows.", {}, {},
				[](struct wb_server *s, const Object &, std::string *) {
					Array list;
					for (int i = 0; i < desktop_count(s); ++i)
						list.push_back(ipc_desktop_json(s, wb::DesktopIndex{i}));
					return Object{{"desktops", list}, {"monitors", ipc_monitors_json(s)}};
				}}},
		{"list_outputs", {"The monitors.", {}, {},
				[](struct wb_server *s, const Object &, std::string *) {
					Array list;
					struct wb_output *o;
					wl_list_for_each(o, &s->outputs, link) {
						struct wlr_output *wo = o->wlr_output;
						list.push_back(Object{
							{"name", wo->name},
							{"description", wo->description ? wo->description : ""},
							{"enabled", wo->enabled || o->powered_off},
							{"powered", wo->enabled},
							{"x", o->geometry.x}, {"y", o->geometry.y},
							{"width", o->geometry.width}, {"height", o->geometry.height},
							{"scale", static_cast<double>(wo->scale)},
							{"mode", Object{{"width", wo->width}, {"height", wo->height},
									{"refresh_mhz", wo->refresh}}},
						});
					}
					return Object{{"outputs", list}};
				}}},
		{"get_version", {"The compositor's name and version.", {}, {},
				[](struct wb_server *, const Object &, std::string *) {
					return Object{{"name", "waybox"}, {"version", WB_BUILD_VERSION},
							{"release", PACKAGE_VERSION}};
				}}},
		{"focus_window", {"Focuses and raises a window.",
				Object{{"window", prop("string", "the window's id, from list_windows")}}, {"window"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					struct wb_toplevel *t = target(s, a, e);
					if (t == nullptr)
						return {};
					/* While the user types: raised and marked, not focused
					 * (as a program's own request without input is). */
					if (typing(s) && focused_toplevel(s) != t) {
						if (toplevel_on_current_desktop(t) && !t->minimized)
							raise_toplevel(t);
						set_toplevel_urgent(t, true);
						Object r = after(t);
						r["held"] = "the user is typing: marked for their attention instead of focused";
						return r;
					}
					/* (focusing brings it into view: its desktop shown;
					 * focus_toplevel brings it back if minimized) */
					if (!toplevel_on_current_desktop(t))
						wb_go_to_desktop(s, t->desktop);
					focus_toplevel(t);
					raise_toplevel(t);
					return after(t);
				}}},
		{"move_window", {"Moves a window.",
				Object{{"window", prop("string", "the window's id, from list_windows")},
						{"x", prop("integer", "its new left edge, in the layout's coordinates")},
						{"y", prop("integer", "its new top edge")}},
				{"window", "x", "y"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					struct wb_toplevel *t = target(s, a, e);
					if (t == nullptr || !shown(t, e))
						return {};
					run_on(s, t, "MoveResizeTo", {{"x", std::to_string(whole(a.at("x")))},
							{"y", std::to_string(whole(a.at("y")))}});
					return after(t);
				}}},
		{"resize_window", {"Resizes a window.",
				Object{{"window", prop("string", "the window's id, from list_windows")},
						{"width", prop("integer", "its new width")},
						{"height", prop("integer", "its new height")}},
				{"window", "width", "height"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					struct wb_toplevel *t = target(s, a, e);
					if (t == nullptr || !shown(t, e))
						return {};
					if (whole(a.at("width")) < 1 || whole(a.at("height")) < 1) {
						*e = "width and height must be at least 1";
						return {};
					}
					run_on(s, t, "MoveResizeTo", {{"width", std::to_string(whole(a.at("width")))},
							{"height", std::to_string(whole(a.at("height")))}});
					return after(t);
				}}},
		{"set_window_state", {"Sets a window's state on or off.",
				Object{{"window", prop("string", "the window's id, from list_windows")},
						{"state", Object{{"type", "string"},
								{"enum", Array{"maximized", "minimized", "fullscreen", "shaded"}},
								{"description", "which state"}}},
						{"on", prop("boolean", "on, or off")}},
				{"window", "state", "on"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					struct wb_toplevel *t = target(s, a, e);
					if (t == nullptr)
						return {};
					const std::string &state = *a.at("state").string();
					bool on = *a.at("on").boolean();
					/* (minimizing the focused window moves the focus) */
					if (state == "minimized" && on && t == focused_toplevel(s) && typing(s)) {
						*e = kTypingError;
						return {};
					}
					/* (directly: the actions skip a window not shown) */
					if (state == "maximized")
						set_toplevel_maximized(t, wb::MaxAxes::both(on));
					else if (state == "minimized")
						set_toplevel_minimized(t, on);
					else if (state == "fullscreen")
						set_toplevel_fullscreen(t, on);
					else if (state == "shaded")
						set_toplevel_shaded(t, on);
					else {
						*e = "state: maximized, minimized, fullscreen or shaded";
						return {};
					}
					return after(t);
				}}},
		{"send_to_desktop", {"Sends a window to a desktop.",
				Object{{"window", prop("string", "the window's id, from list_windows")},
						{"desktop", prop("integer", "the desktop's number, from 1")}},
				{"window", "desktop"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					struct wb_toplevel *t = target(s, a, e);
					if (t == nullptr)
						return {};
					int d = whole(a.at("desktop"));
					if (d < 1 || d > desktop_count(s)) {
						*e = "no such desktop (from 1 to " + std::to_string(desktop_count(s)) + ")";
						return {};
					}
					/* (sending the focused window away moves the focus) */
					if (t == focused_toplevel(s) && wb::DesktopIndex::from_number(d) != t->desktop &&
							typing(s)) {
						*e = kTypingError;
						return {};
					}
					/* (the user's view stays where it is: SendToDesktop follows by
					 * default) */
					run_on(s, t, "SendToDesktop", {{"to", std::to_string(d)}, {"follow", "no"}});
					return after(t);
				}}},
		{"switch_desktop", {"Shows another desktop.",
				Object{{"desktop", prop("integer", "the desktop's number, from 1")}}, {"desktop"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					int d = whole(a.at("desktop"));
					if (session_locked(s)) {
						*e = "the screen is locked";
						return {};
					}
					/* (another desktop shown: another window focused) */
					if (typing(s) && wb::DesktopIndex::from_number(d) != s->current_desktop) {
						*e = kTypingError;
						return {};
					}
					if (d < 1 || d > desktop_count(s)) {
						*e = "no such desktop (from 1 to " + std::to_string(desktop_count(s)) + ")";
						return {};
					}
					run_on(s, nullptr, "GoToDesktop", {{"to", std::to_string(d)}});
					return Object{{"desktop", static_cast<double>(s->current_desktop.number())}};
				}}},
		{"close_window", {"Asks a window to close, as its close button.",
				Object{{"window", prop("string", "the window's id, from list_windows")}}, {"window"},
				[](struct wb_server *s, const Object &a, std::string *e) -> Object {
					struct wb_toplevel *t = target(s, a, e);
					if (t == nullptr)
						return {};
					/* (directly: the action skips a window not shown, and this one
					 * may be on another desktop) */
					std::string id = *a.at("window").string();
					view_close(t);
					return Object{{"asked_to_close", id}};
				}}},
		{"check_window", {"Whether a window's program answers, checked now.",
				Object{{"window", prop("string", "the window's id, from list_windows")}}, {"window"},
				nullptr, [](struct wb_server *s, const Object &a, Tool::Done done) {
					check_window(s, *a.at("window").string(), std::move(done));
				}}},
		{"kill_window", {"Ends a window's program: SIGTERM, or SIGKILL with force.",
				Object{{"window", prop("string", "the window's id, from list_windows")},
						{"force", prop("boolean", "end it at once (SIGKILL): only within "
								"a few seconds of a first call that asked it to end")}},
				{"window"}, kill_window}},
		{"window_process", {"What a window's process is doing.",
				Object{{"window", prop("string", "the window's id, from list_windows")}},
				{"window"}, window_process}},
		{"check_config", {"Waybox's parser on a proposed rc.xml, nothing applied.",
				Object{{"rc_xml", prop("string", "the whole rc.xml, as it would be written")}},
				{"rc_xml"},
				[](struct wb_server *, const Object &args, std::string *) {
					std::string problem;
					bool ok = check_config_text(*args.at("rc_xml").string(), &problem);
					Object out{{"ok", ok}};
					if (!ok)
						out["problem"] = problem;
					return out;
				}}},
		{"write_config", {"Replace the user's rc.xml (Waybox's settings) with a new one: checked "
				"first (check_config), the old one kept as rc.xml.bak, then Waybox reconfigures. "
				"The user is shown the change and asked. Read the current rc.xml first: if it "
				"changes before the user answers, the call is refused.",
				Object{{"rc_xml", prop("string", "the whole new rc.xml")}},
				{"rc_xml"}, write_config}},
		{"run_command", {"Run a command as Waybox's Execute action runs it (by /bin/sh -c, "
				"detached, no output returned). The user is asked each time; their stop key "
				"ends it and everything it started.",
				Object{{"command", prop("string", "the command line, as rc.xml's <command>")}},
				{"command"}, run_command}},
		{"run_action", {"Run an rc.xml action by name, as a key binding would (Execute runs as "
				"run_command does). The user is asked each time.",
				Object{{"action", prop("string", "the action's rc.xml name: Reconfigure, GoToDesktop, "
								"ToggleShowDesktop, Execute…")},
						{"options", Object{{"type", "object"},
								{"additionalProperties", Object{{"type", "string"}}},
								{"description", "its options by their rc.xml names, as strings "
										"({\"to\": \"2\"}, {\"command\": \"foot\"})"}}},
						{"window", prop("string", "a window's id (list_windows), for an action on "
								"a window")}},
				{"action"}, run_rc_action}},
	};
	return t;
}

/* The tools, on the main thread: each answered at once. */
class Tools : public wb::agent::ToolSource {
public:
	explicit Tools(struct wb_server *server) : server_(server) {}
	Array list_tools() override {
		Array out;
		for (const auto &[name, tool] : tools()) {
			Array required;
			for (const std::string &r : tool.required)
				required.push_back(r);
			Object schema{{"type", "object"}, {"properties", tool.input},
					{"additionalProperties", false}};
			if (!required.empty())
				schema["required"] = required;
			out.push_back(Object{{"name", name}, {"description", tool.description},
					{"inputSchema", schema}});
		}
		return out;
	}
	void call(wb::agent::McpServer &server, const Value &id, const std::string &name,
			const Object &args, const Object &) override {
		auto it = tools().find(name);
		if (it == tools().end()) {
			server.fail(id, -32602, "unknown tool: " + name);
			return;
		}
		/* The arguments its schema names, as their type: nothing else. */
		const Tool &tool = it->second;
		for (const auto &[k, v] : args)
			if (!tool.input.contains(k)) {
				server.fail(id, -32602, name + ": no argument " + k);
				return;
			}
		/* Each argument as its schema types it; the required ones there. */
		for (const auto &[k, v] : args) {
			const Value *type = tool.input.at(k).get("type");
			std::string want = type != nullptr && type->string() ? *type->string() : "string";
			bool fits = want == "string" ? v.string() != nullptr
					: want == "boolean" ? v.boolean() != nullptr
					: want == "integer" ? whole_number(v)
					: want == "object" ? v.object() != nullptr
					: false;
			if (const Value *e = tool.input.at(k).get("enum"); fits && e != nullptr && e->array())
				fits = std::ranges::find(*e->array(), v) != e->array()->end();
			if (!fits) {
				server.fail(id, -32602, name + ": " + k + " must be " +
						(want == "integer" ? "a whole number, at most a million either way" : "a " + want) +
						(tool.input.at(k).get("enum") ? " (one of its values)" : ""));
				return;
			}
		}
		for (const std::string &r : tool.required)
			if (!args.contains(r)) {
				server.fail(id, -32602, name + ": " + r + " is needed");
				return;
			}
		/* A script's policy may refuse what the hub allowed (wb.policy("mcp")). */
		if (auto why = script_mcp_policy(kCompositorProviderId, name, args)) {
			server.complete(id, Object{
				{"content", Array{Object{{"type", "text"}, {"text", *why}}}},
				{"isError", true},
			});
			return;
		}
		if (tool.run_later) {
			/* (answered through the provider running then: never this
			 * server by reference, which may be gone) */
			tool.run_later(server_, args, [id](Object result, std::string error) {
				if (g_provider == nullptr)
					return;  /* (the provider went meanwhile) */
				wb::agent::McpServer &server = provider_mcp();
				if (!error.empty())
					server.complete(id, Object{
						{"content", Array{Object{{"type", "text"}, {"text", error}}}},
						{"isError", true},
					});
				else
					server.complete(id, Object{
						{"content", Array{Object{{"type", "text"}, {"text", wb::json::dump(result)}}}},
						{"structuredContent", std::move(result)},
					});
				deliver_later();
			});
			return;
		}
		std::string error;
		Object result = tool.run(server_, args, &error);
		if (!error.empty()) {
			/* A result marked as an error: the tool ran, and says why not. */
			server.complete(id, Object{
				{"content", Array{Object{{"type", "text"}, {"text", error}}}},
				{"isError", true},
			});
			return;
		}
		server.complete(id, Object{
			{"content", Array{Object{{"type", "text"}, {"text", wb::json::dump(result)}}}},
			{"structuredContent", std::move(result)},
		});
	}

private:
	struct wb_server *server_;
};

}  // namespace

/* An MCP server on a socket to the hub, on the main loop. */
struct McpEndpoint {
	struct wb_server *server = nullptr;
	int fd = -1;
	struct wl_event_source *source = nullptr;
	std::string in, out;
	virtual ~McpEndpoint() = default;
	virtual wb::agent::McpServer &server_mcp() = 0;
	/* The hub closed it (or it broke): reading stopped. */
	virtual void closed() {}
};

struct AgentToolsProvider : McpEndpoint {
	Tools tools{nullptr};
	wb::agent::McpServer mcp{"waybox", WB_BUILD_VERSION, 8, &tools};
	wb::agent::McpServer &server_mcp() override { return mcp; }
};

namespace {

/* A script's tools (wb.mcp_tool), as a provider of their own: answered at
 * once, under the scripts' time budget. */
class ScriptTools : public wb::agent::ToolSource {
public:
	explicit ScriptTools(std::string id) : id_(std::move(id)) {}
	Array list_tools() override { return script_tool_list(id_); }
	void call(wb::agent::McpServer &server, const Value &id, const std::string &name,
			const Object &args, const Object &) override {
		if (auto why = script_mcp_policy(id_, name, args)) {
			server.complete(id, Object{
				{"content", Array{Object{{"type", "text"}, {"text", *why}}}},
				{"isError", true},
			});
			return;
		}
		auto result = script_tool_call(id_, name, args);
		if (!result) {
			server.fail(id, -32602, "unknown tool: " + name);
			return;
		}
		server.complete(id, std::move(*result));
	}

private:
	std::string id_;
};

struct HostedProvider : McpEndpoint {
	ScriptTools tools;
	wb::agent::McpServer mcp;
	explicit HostedProvider(const std::string &id)
		: tools(id), mcp("waybox", WB_BUILD_VERSION, 8, &tools) {}
	wb::agent::McpServer &server_mcp() override { return mcp; }
	void closed() override;
};

/* The hosted providers' sockets open now. */
std::vector<std::unique_ptr<HostedProvider>> g_hosted;

void stop_reading(McpEndpoint *p) {
	if (p->source != nullptr) {
		wl_event_source_remove(p->source);
		p->source = nullptr;
	}
}

/* What's queued, written as far as the socket takes it; the rest waits for
 * it to be writable. */
void flush(McpEndpoint *p) {
	while (!p->out.empty()) {
		ssize_t n = write(p->fd, p->out.data(), p->out.size());
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			wlr_log_errno(WLR_ERROR, "agent tools: the hub's tools socket");
			p->out.clear();
			stop_reading(p);
			p->closed();
			return;
		}
		p->out.erase(0, static_cast<size_t>(n));
	}
	if (p->source != nullptr)
		wl_event_source_fd_update(p->source,
				WL_EVENT_READABLE | (p->out.empty() ? 0 : WL_EVENT_WRITABLE));
}

int on_fd(int, uint32_t mask, void *data) {
	auto *p = static_cast<McpEndpoint *>(data);
	if (mask & WL_EVENT_WRITABLE) {
		flush(p);
		if (p->source == nullptr)
			return 0;  /* (closed: `p` may be gone) */
	}
	if (mask & WL_EVENT_READABLE) {
		char buf[65536];
		for (;;) {
			ssize_t n = read(p->fd, buf, sizeof(buf));
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;
			if (n <= 0) {
				stop_reading(p);  /* the hub went (its supervision sees it) */
				p->closed();
				return 0;
			}
			p->in.append(buf, static_cast<size_t>(n));
			size_t start = 0;
			for (size_t nl; (nl = p->in.find('\n', start)) != std::string::npos; start = nl + 1) {
				std::string_view line(p->in.data() + start, nl - start);
				if (!line.empty())
					for (std::string &o : p->server_mcp().receive(line))
						p->out += o + '\n';
			}
			p->in.erase(0, start);
			if (p->in.size() > kMaxFrame) {
				wlr_log(WLR_ERROR, "agent tools: a message from the hub past MaxFrame");
				stop_reading(p);
				p->closed();
				return 0;
			}
		}
		flush(p);
		if (p->source == nullptr)
			return 0;
	}
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		stop_reading(p);
		p->closed();
	}
	return 0;
}

/* Closed: its descriptor now, the rest on idle (the handler that saw it
 * close may still be using it). */
struct wl_event_source *g_hosted_sweep = nullptr;

void HostedProvider::closed() {
	if (fd >= 0)
		close(fd);
	fd = -1;
	if (g_hosted_sweep != nullptr)
		return;
	g_hosted_sweep = wl_event_loop_add_idle(wl_display_get_event_loop(server->wl_display),
			[](void *) {
		g_hosted_sweep = nullptr;
		std::erase_if(g_hosted, [](const auto &h) { return h->fd < 0; });
	}, nullptr);
}

bool nonblocking(int fd) {
	int flags = fcntl(fd, F_GETFL);
	return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0;
}

}  // namespace

bool agent_tools_hosted_start(struct wb_server *server, int fd, const std::string &id) {
	if (!nonblocking(fd)) {
		close(fd);
		return false;
	}
	auto h = std::make_unique<HostedProvider>(id);
	h->server = server;
	h->fd = fd;
	h->source = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), fd,
			WL_EVENT_READABLE, on_fd, h.get());
	g_hosted.push_back(std::move(h));
	return true;
}

void agent_tools_hosted_close_all() {
	for (auto &h : g_hosted) {
		stop_reading(h.get());
		if (h->fd >= 0)
			close(h->fd);
		h->fd = -1;
	}
	if (g_hosted_sweep == nullptr)
		g_hosted.clear();  /* (else on the sweep's idle: one may be in its handler) */
}

AgentToolsProvider *agent_tools_provider_start(struct wb_server *server, int fd) {
	if (!nonblocking(fd)) {
		close(fd);
		return nullptr;
	}
	auto *p = new AgentToolsProvider;
	p->server = server;
	p->tools = Tools(server);
	p->fd = fd;
	p->source = wl_event_loop_add_fd(wl_display_get_event_loop(server->wl_display), fd,
			WL_EVENT_READABLE, on_fd, p);
	g_provider = p;
	return p;
}

std::string agent_tools_kill_note(struct wb_server *server, const std::string &window) {
	struct wb_toplevel *t = window_by_id(server, window);
	if (t == nullptr || t->kind != wb_view_kind::Xdg)
		return {};
	uid_t uid = 0;
	pid_t pid = view_pid(t, &uid);
	if (pid <= 1)
		return {};
	auto all = windows_of(server, pid);
	std::string apps;
	for (size_t i = 0; i < all.size() && i < 6; ++i) {
		const char *a = view_app_id(all[i]);
		apps += (i ? ", " : "") + std::string(a != nullptr && *a ? a : "(no app id)");
	}
	if (all.size() > 6)
		apps += ", \u2026";
	std::string prog = "It ends that window's program (process " + std::to_string(pid) + ")";
	if (all.size() <= 1)
		return prog + ", with any unsaved work.";
	return prog + " and all " + std::to_string(all.size()) + " of its windows (" + apps +
			"), with any unsaved work.";
}

namespace {

wb::agent::McpServer &provider_mcp() {
	return g_provider->mcp;
}

/* An answer given later: out to the hub. */
void deliver_later() {
	AgentToolsProvider *p = g_provider;
	if (p == nullptr || p->source == nullptr)
		return;
	for (std::string &o : p->server_mcp().take_output())
		p->out += o + '\n';
	flush(p);
}

}  // namespace

void agent_tools_provider_stop(AgentToolsProvider *p) {
	if (p == nullptr)
		return;
	stop_reading(p);
	if (p->fd >= 0)
		close(p->fd);
	if (g_provider == p)
		g_provider = nullptr;
	/* (checks under way: their answers have nowhere to go) */
	g_checks.clear();
	if (g_check_timer != nullptr) {
		wl_event_source_remove(g_check_timer);
		g_check_timer = nullptr;
	}
	delete p;
}
