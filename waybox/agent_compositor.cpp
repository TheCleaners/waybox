/*
 * The compositor's side of org.freedesktop.AgentCompositor1
 * (agent_compositor.hpp).
 */
#include "waybox/glib_ptr.hpp"
#include "waybox/agent_compositor.hpp"
#include "waybox/ask_card.hpp"
#include "waybox/platform.hpp"

#include <gio/gio.h>
#include <xkbcommon/xkbcommon.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <ranges>
#include <mutex>
#include <string>
#include <latch>
#include <thread>
#include <vector>

extern char **environ;

#include "agent_compositor_xml.h"
#include "script.h"
#include "waybox/server.h"
#include "waybox/wlroots.hpp"
#include "waybox/session_lock.h"
#include "waybox/agent_tools_provider.hpp"
#include "waybox/proc_info.hpp"
#include "waybox/xdg_shell.h"
#include "waybox/agent_settings_files.hpp"
#include "waybox/ask.hpp"
#include "waybox/atomic_file.hpp"
#include "waybox/async.hpp"
#include "waybox/glib_thread.hpp"
#include "waybox/ini_doc.hpp"
#include "waybox/threads.hpp"
#include "waybox/agent_capture.hpp"
#include "waybox/agent_indicator.hpp"
#include "waybox/cycle_outline.hpp"
#include "waybox/private_windows.hpp"
#include "waybox/process_groups.hpp"
#include "waybox/whole_chars.hpp"
#include "waybox/xdg_shell.h"

namespace {

constexpr const char *kPath = "/org/freedesktop/AgentCompositor1";
constexpr const char *kIface = "org.freedesktop.AgentCompositor1";
constexpr guint32 kVersion = 1;
/* Tunables (doc/agent-tools.md, "Tunables"): HubRestarts, 3 in 1 min; the
 * delay before each restart grows from a second. */
constexpr size_t kHubRestarts = 3;
constexpr std::chrono::seconds kHubRestartWindow{60};
constexpr std::chrono::milliseconds kHubRestartDelay{1000};
/* A capture stays on the indicator this long: long enough to be seen,
 * however quick the capture was. */
constexpr std::chrono::seconds kCaptureShown{4};
/* Capture's max_size: its default, and the bounds any request is held to. */
constexpr unsigned kCaptureDefaultSize = 1568, kCaptureMinSize = 64, kCaptureMaxSize = 4096;

/* What the hub may read at any time, from the D-Bus thread: kept by the
 * main thread. */
struct Snapshot {
	std::mutex mutex;
	bool locked = false, away = false, stopped = false, busy = false;
	/* Activation tokens made from the user's own act (RedeemActivation):
	 * by name, the process that made them; each redeemed once, gone when
	 * wlroots drops the token (used, or its timeout). */
	std::unordered_map<std::string, pid_t> user_tokens;
	wb::GObjectPtr<GDBusConnection> conn;  /* set once connected */
	std::atomic<uint32_t> next_question{1};
	std::weak_ptr<wb::MainQueue> queue;  /* where Ask's questions go */
	/* UiRequest: UI providers with a request open (their connection's
	 * id → the process), its window agent UI meanwhile. Set here, on the
	 * D-Bus thread, before UiRequest answers: the hub sends the request on
	 * only then, so the window can't map first. */
	struct UiProc {
		pid_t pid = -1;
		double started = 0;  /* (proc_clock: a pid used again isn't it) */
		double pause_ms = 500;
	};
	std::unordered_map<std::string, UiProc> ui_procs;
	/* The providers it hosts (scripts' tools): Id and manifest, as
	 * ListProviders gives them; set on the main thread. */
	std::vector<std::pair<std::string, std::string>> hosted;

	/* The connection, with a reference of the caller's own (it may go on
	 * another thread meanwhile), or none. */
	wb::GObjectPtr<GDBusConnection> connection() {
		std::lock_guard lock(mutex);
		return wb::GObjectPtr<GDBusConnection>(wb::ref(conn.get()));
	}
};

/* The connection, on the shared GLib thread: only ever touched there. */
struct Conn {
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	wb::GObjectPtr<GDBusConnection> conn;
	guint registration = 0;
	std::shared_ptr<Snapshot> snap;
	std::weak_ptr<wb::MainQueue> queue;
	/* The hub closed it: the main thread ends that hub (once). */
	std::function<void()> on_closed;
};

/* For the session, while agent tools are on: the hub it runs (one at a
 * time, each with a connection of its own) and the state that outlives
 * any one hub (the snapshot: the stopped state, kept through restarts). */
struct AgentCompositor {
	struct wb_server *server = nullptr;
	std::string command;
	pid_t hub = -1;
	std::shared_ptr<Snapshot> snap = std::make_shared<Snapshot>();
	std::shared_ptr<Conn> conn;
	AgentToolsProvider *tools = nullptr;  /* this hub's: the compositor's tools */
	std::deque<std::chrono::steady_clock::time_point> crashes;
	bool given_up = false;
	/* The stop key (StopKey=), and what it last told the user. */
	uint32_t stop_mods = WLR_MODIFIER_LOGO;
	uint32_t stop_sym = XKB_KEY_Escape;
	std::string stop_name = "Super+Escape";
	bool resume_asked = false;
	std::unique_ptr<wb::AgentIndicator> indicator;
	wb::TaskScope restarts;  /* a restart waiting its delay (dropped with this) */
	/* The last deliberate physical act each client was given (its event's
	 * serial), until a token is made from it: a token whose serial is that
	 * one is the user's act (main thread only). */
	std::unordered_map<struct wl_client *, uint32_t> acts;
	wb::Listener new_token;
	/* The last capture, shown for kCaptureShown: who made it (the user's
	 * label for the assistant, escaped), and the hold's end. */
	std::string captured_by;
	std::chrono::steady_clock::time_point captured_until{};
	wb::TaskScope capture_shown;
	/* Around the window captured, while the hold lasts and it's shown. */
	std::unique_ptr<wb::CycleOutline> capture_outline;
	/* Asking about a private window: the click waiting on the user's
	 * answer (one at a time), and the private windows they've shared,
	 * which Capture then takes for an ask's grant (until the stop key).
	 * Each ask asks again ("Share It": that one ask); only "Don't Ask"
	 * spares the card. */
	struct PendingAsk {
		std::string window, ask, app_id;
	};
	std::optional<PendingAsk> pending_private;
	std::unordered_set<std::string> shared_private;
	/* SetOffers' "asks": (id, label), in order. */
	std::vector<std::pair<std::string, std::string>> asks;
};

AgentCompositor *g_ac = nullptr;  /* one per compositor */
/* Commands run for agents (run_command, run_action's Execute): each in a
 * process group of its own, ended at the stop key and when agent tools
 * are turned off, through the event loop (SIGKILL on its timer): never
 * waited for, but at Waybox's exit. Outlives the agent tools that ran
 * them, so what's still ending is still seen to its end. */
wb::ProcessGroups *g_commands = nullptr;  /* (no static destructor: after the loop, it mustn't run) */

/* The commands run for agents end: SIGTERM to each group now, SIGKILL to
 * what's left in a moment, on the event loop's timer. */
void end_commands(const char *why) {
	if (g_commands == nullptr || g_commands->leaders().empty())
		return;
	wlr_log(WLR_INFO, "wb-agents ending %zu commands (%s)", g_commands->leaders().size(), why);
	g_commands->end_all();
}

/* The indicator's state: stopped first, then a hub that isn't there (down,
 * between restarts, given up on), else nothing. */
void refresh_indicator(AgentCompositor *ac) {
	bool stopped;
	{
		std::lock_guard lock(ac->snap->mutex);
		stopped = ac->snap->stopped;
	}
	using S = wb::AgentIndicator::State;
	S s = stopped ? S::Stopped : (ac->hub <= 0 || ac->given_up) ? S::Unavailable
			: std::chrono::steady_clock::now() < ac->captured_until ? S::Captured : S::Hidden;
	if (s == S::Hidden && ac->indicator == nullptr)
		return;
	if (ac->indicator == nullptr)
		ac->indicator = std::make_unique<wb::AgentIndicator>(ac->server, wb_osd_style(ac->server));
	ac->indicator->set(s, ac->stop_name, s == S::Captured ? ac->captured_by : std::string());
}

GVariant *bool_prop(bool v) { return g_variant_new_boolean(v); }

/* A dictionary's string list ("as") by its key: empty if it has none. */
std::vector<std::string> strings(GVariant *dict, const char *key);

std::string text_of(GVariant *dict, const char *key) {
	const char *s = nullptr;
	return g_variant_lookup(dict, key, "&s", &s) && s != nullptr ? s : "";
}

/* A provider's fields (Confirm, kind provider), as the card lays them out:
 * at most 200 tools, 200 arguments each (the rest counted, and in "lines").
 * Without its tools, none: the card shows "lines" as before. */
wb::ProviderFacts provider_facts(GVariant *c) {
	wb::ProviderFacts f;
	f.sandbox = text_of(c, "sandbox");
	wb::GVariantPtr tools{g_variant_lookup_value(c, "tools", G_VARIANT_TYPE("aa{sv}"))};
	if (!tools)
		return f;
	f.given = true;
	f.id = text_of(c, "id");
	f.name = text_of(c, "name");
	f.exec = text_of(c, "exec");
	f.icon = text_of(c, "icon");
	f.description = text_of(c, "description");
	f.note = text_of(c, "note");
	f.description_plain = text_of(c, "description_plain");
	gboolean changed = FALSE;
	g_variant_lookup(c, "tools_changed", "b", &changed);
	f.tools_changed = changed;
	gboolean hosted = FALSE;
	g_variant_lookup(c, "hosted", "b", &hosted);
	f.hosted = hosted;
	if (wb::GVariantPtr loads{g_variant_lookup_value(c, "loads", G_VARIANT_TYPE_STRING_ARRAY)})
		for (size_t i = 0; i < g_variant_n_children(loads.get()) && f.loads.size() < 64; ++i) {
			wb::GVariantPtr one{g_variant_get_child_value(loads.get(), i)};
			f.loads.emplace_back(g_variant_get_string(one.get(), nullptr));
		}
	gboolean known = FALSE;
	g_variant_lookup(c, "arguments_known", "b", &known);
	f.arguments_known = known;
	for (size_t i = 0; i < g_variant_n_children(tools.get()); ++i) {
		wb::GVariantPtr t{g_variant_get_child_value(tools.get(), i)};
		if (f.tools.size() >= 200) {
			f.more_tools.push_back(text_of(t.get(), "sensitivity"));
			continue;
		}
		wb::ProviderTool tool{text_of(t.get(), "name"), text_of(t.get(), "title"), text_of(t.get(), "sensitivity"),
				text_of(t.get(), "reach"), text_of(t.get(), "description"), text_of(t.get(), "description_plain"), {}, 0,
				text_of(t.get(), "unchecked")};
		wb::GVariantPtr args{g_variant_lookup_value(t.get(), "arguments", G_VARIANT_TYPE("aa{sv}"))};
		for (size_t j = 0; args && j < g_variant_n_children(args.get()); ++j) {
			if (tool.args.size() >= 200) {
				tool.args_more = g_variant_n_children(args.get()) - j;
				break;
			}
			wb::GVariantPtr a{g_variant_get_child_value(args.get(), j)};
			wb::ProviderArg arg{text_of(a.get(), "name"), text_of(a.get(), "type"),
					text_of(a.get(), "description"), {}, 0, false};
			for (std::string &v : strings(a.get(), "values"))
				arg.values += (arg.values.empty() ? "" : ", ") + v;
			guint32 depth = 0;
			g_variant_lookup(a.get(), "depth", "u", &depth);
			arg.depth = static_cast<int>(std::min<guint32>(depth, 6));
			gboolean required = FALSE;
			g_variant_lookup(a.get(), "required", "b", &required);
			arg.required = required;
			tool.args.push_back(std::move(arg));
		}
		f.tools.push_back(std::move(tool));
	}
	return f;
}

std::vector<std::string> strings(GVariant *dict, const char *key) {
	std::vector<std::string> out;
	GVariantIter *raw = nullptr;
	if (!g_variant_lookup(dict, key, "as", &raw))
		return out;
	wb::GVariantIterPtr it(raw);
	const char *s = nullptr;
	while (g_variant_iter_next(it.get(), "&s", &s))
		out.emplace_back(s);
	return out;
}

/* Capture works here: a sealed memfd to answer with. */
bool capture_supported() {
#if defined(__linux__) || defined(__FreeBSD__)
	return true;
#else
	WB_PLATFORM_FALLBACK("Capture (no sealed memfd here)");
	return false;
#endif
}

/* OpenProvider, on the main thread: a socket pair, one end served with
 * the provider's tools, the other the answer. Only a provider hosted now. */
void open_provider_on_main(wb::GObjectPtr<GDBusMethodInvocation> inv, const std::string &id) {
	auto refuse = [&](const char *name, const std::string &why) {
		wlr_log(WLR_INFO, "agent tools: OpenProvider %s refused: %s", id.c_str(), why.c_str());
		g_dbus_method_invocation_return_dbus_error(inv.release(), name, why.c_str());
	};
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return refuse("org.freedesktop.DBus.Error.Failed", "agent tools are off");
	auto hosted = script_tool_providers();
	if (std::ranges::none_of(hosted, [&id](const ScriptToolProvider &p) { return p.id == id; }))
		return refuse("org.freedesktop.DBus.Error.UnknownObject", "no such provider: " + id);
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
		return refuse("org.freedesktop.DBus.Error.Failed", std::string("no socket pair: ") +
				strerror(errno));
	wb::UniqueFd theirs(sv[1]);
	if (!agent_tools_hosted_start(ac->server, sv[0], id))
		return refuse("org.freedesktop.DBus.Error.Failed", "its socket can't be served");
	wb::GObjectPtr<GUnixFDList> fds(g_unix_fd_list_new());
	wb::GErrorPtr err;
	gint index = g_unix_fd_list_append(fds.get(), theirs.get(), wb::out_ptr(err));
	if (index < 0)
		return refuse("org.freedesktop.DBus.Error.Failed", err->message);
	wlr_log(WLR_INFO, "agent tools: %s opened", id.c_str());
	g_dbus_method_invocation_return_value_with_unix_fd_list(inv.release(),
			g_variant_new("(h)", index), fds.get());
}

/* Capture, on the main thread: refused while locked or stopped; the window
 * drawn; the indicator shows it; answered with the memfd. */
void capture_on_main(wb::GObjectPtr<GDBusMethodInvocation> inv, const std::string &window,
		const std::string &who, unsigned max_size, bool by_ask) {
	auto refuse = [&](const char *name, const std::string &why) {
		wlr_log(WLR_INFO, "wb-capture refused %s: %s", window.c_str(), why.c_str());
		g_dbus_method_invocation_return_dbus_error(inv.release(), name, why.c_str());
	};
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return refuse("org.freedesktop.DBus.Error.Failed", "agent tools are off");
	if (session_locked(ac->server))
		return refuse("org.freedesktop.DBus.Error.AccessDenied", "the screen is locked");
	{
		std::lock_guard lock(ac->snap->mutex);
		if (ac->snap->stopped)
			return refuse("org.freedesktop.DBus.Error.AccessDenied", "assistants are stopped");
	}
	struct wb_toplevel *t = toplevel_by_id(ac->server, window);
	if (t == nullptr)
		return refuse("org.freedesktop.DBus.Error.UnknownObject", "no such window");
	/* Private: only for an ask's grant, on a window the user chose to
	 * share when asked (the hub alone can't open it). */
	if (wb::window_is_private(ac->server, t) && !(by_ask && ac->shared_private.contains(window)))
		return refuse("org.freedesktop.DBus.Error.AccessDenied",
				"a private window (the user's rule, or the app's own wish): not captured");
	std::string why;
	auto image = wb::capture_window(t, max_size, &why);
	if (!image)
		return refuse("org.freedesktop.DBus.Error.Failed", why);
	/* Shown before it's answered: no capture unseen. */
	ac->captured_by = wb::AskModel::escaped(who, 32);
	ac->captured_until = std::chrono::steady_clock::now() + kCaptureShown;
	refresh_indicator(ac);
	/* Which window: outlined by the compositor (no app can fake that, as
	 * it could a name), when it's on screen; a minimized one or one on
	 * another desktop has the indicator alone. */
	/* (a minimized window's node is off too) */
	bool shown = t->scene_tree != nullptr && t->scene_tree->node.enabled &&
			toplevel_on_current_desktop(t);
	if (shown) {
		if (!ac->capture_outline)
			ac->capture_outline = std::make_unique<wb::CycleOutline>(ac->server);
		ac->capture_outline->show(t);
		wlr_log(WLR_INFO, "wb-capture-outline %s", window.c_str());
	} else {
		ac->capture_outline.reset();
	}
	ac->capture_shown.spawn([](AgentCompositor *ac) -> wb::Task<void> {
		co_await wb::sleep_for(*ac->server->main_sched, kCaptureShown);
		/* (only while `ac` lives: its scope's task) */
		if (std::chrono::steady_clock::now() >= ac->captured_until)
			ac->capture_outline.reset();
		refresh_indicator(ac);
	}(ac));
	wlr_log(WLR_INFO, "wb-capture %s %dx%d %zu bytes", window.c_str(), image->width, image->height,
			image->bytes);
	wb::GObjectPtr<GUnixFDList> fds(g_unix_fd_list_new());
	wb::GErrorPtr err;
	gint index = g_unix_fd_list_append(fds.get(), image->fd.get(), wb::out_ptr(err));
	if (index < 0)
		return refuse("org.freedesktop.DBus.Error.Failed", err->message);
	g_dbus_method_invocation_return_value_with_unix_fd_list(inv.release(),
			g_variant_new("(h)", index), fds.get());
}

void on_method(GDBusConnection *, const char *, const char *, const char *,
		const char *method, GVariant *params, GDBusMethodInvocation *invocation, gpointer data) {
	auto *snap = static_cast<Snapshot *>(data);
	if (g_strcmp0(method, "Hello") == 0) {
		bool locked;
		{
			std::lock_guard lock(snap->mutex);
			locked = snap->locked;
		}
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
		g_variant_builder_add(&b, "{sv}", "name", g_variant_new_string("waybox"));
		/* What this version supports (doc/agent-tools.md, "What a
		 * compositor provides"): capture (a window; outputs later) and the
		 * indicator; not yet input, processes or Agent UI (their steps
		 * bring them; absent is no). */
		g_variant_builder_add(&b, "{sv}", "window_menu", bool_prop(true));
		g_variant_builder_add(&b, "{sv}", "agent_ui", bool_prop(true));
		/* (scripts' tools: ListProviders, OpenProvider) */
		g_variant_builder_add(&b, "{sv}", "providers", bool_prop(true));
		{
			std::lock_guard lock(snap->mutex);
			snap->ui_procs.clear();  /* (a new hub: the last one's are over) */
		}
		g_variant_builder_add(&b, "{sv}", "capture", bool_prop(capture_supported()));
		g_variant_builder_add(&b, "{sv}", "input", bool_prop(false));
		g_variant_builder_add(&b, "{sv}", "indicator", bool_prop(true));
		g_variant_builder_add(&b, "{sv}", "locked", bool_prop(locked));
		/* The manifest of the compositor's own tools (AGENT_COMPOSITOR_TOOLS_FD). */
		g_variant_builder_add(&b, "{sv}", "provider", g_variant_new_string(kCompositorProviderId));
		g_dbus_method_invocation_return_value(invocation,
				g_variant_new("(ua{sv})", kVersion, &b));
		return;
	}
	if (g_strcmp0(method, "Ask") == 0) {
		/* Read here (the GLib thread), shown on the main thread. */
		GVariant *raw = nullptr;
		g_variant_get(params, "(@a{sv})", &raw);
		wb::GVariantPtr held(raw);
		GVariant *q = raw;
		wb::AskQuestion question;
		question.id = snap->next_question++;
		auto str = [&](const char *k) {
			const char *v = nullptr;
			return g_variant_lookup(q, k, "&s", &v) && v != nullptr ? std::string(v) : std::string();
		};
		question.profile = str("profile");
		question.label = str("label");
		question.agent_claim = str("agent_claim");
		question.agent_purpose = str("agent_purpose");
		question.provider = str("provider");
		question.provider_id = str("provider_id");
		question.tool = str("tool");
		question.tool_title = str("tool_title");
		question.sensitivity = str("sensitivity");
		question.arguments = str("arguments");
		question.digest = str("digest");
		question.window = str("window");
		question.reason = str("reason");
		gboolean b = FALSE;
		if (g_variant_lookup(q, "expanded", "b", &b))
			question.expanded = b;
		if (g_variant_lookup(q, "remote", "b", &b))
			question.remote = b;
		guint32 u = 0;
		if (g_variant_lookup(q, "timed_for", "u", &u))
			question.timed_for = u;
		guint32 pause = 500;
		g_variant_lookup(q, "input_pause_ms", "u", &pause);
		/* (a floor and a ceiling, whatever the hub sends) */
		double pause_ms = std::clamp<double>(pause, 100, 5000);
		question.summary = strings(q, "summary");
		question.scopes = strings(q, "scopes");
		uint32_t id = question.id;
		if (auto qu = snap->queue.lock())
			qu->post([question = std::move(question), pause_ms] {
				if (g_ac != nullptr)
					ask_enqueue(g_ac->server, question, pause_ms);
			});
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", id));
		return;
	}
	if (g_strcmp0(method, "Confirm") == 0) {
		/* A change that raises power: drawn and answered as a question.
		 * Kinds this version draws: "level" (the settings' values). */
		GVariant *raw = nullptr;
		g_variant_get(params, "(@a{sv})", &raw);
		wb::GVariantPtr held(raw);
		GVariant *c = raw;
		const char *kind = nullptr;
		/* "resume" (a surface's Propose, through the hub): the compositor's
		 * own card, while stopped; answered by Resumed, not Confirmed. */
		if (g_variant_lookup(c, "kind", "&s", &kind) && g_strcmp0(kind, "resume") == 0) {
			if (auto qu = snap->queue.lock())
				qu->post([] {
					if (g_ac != nullptr)
						agent_compositor_propose_resume(g_ac->server);
				});
			g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", 0u));
			return;
		}
		if (kind == nullptr || (g_strcmp0(kind, "level") != 0 && g_strcmp0(kind, "binding") != 0 &&
				g_strcmp0(kind, "provider") != 0 && g_strcmp0(kind, "portal") != 0)) {
			g_dbus_method_invocation_return_dbus_error(invocation,
					"org.freedesktop.DBus.Error.NotSupported",
					"this version of the compositor confirms only kinds \"level\", \"binding\", \"provider\", \"portal\" and \"resume\"");
			return;
		}
		wb::AskQuestion question;
		question.confirm = true;
		question.kind = kind;
		question.id = snap->next_question++;
		const char *digest = nullptr;
		if (g_variant_lookup(c, "digest", "&s", &digest) && digest != nullptr)
			question.digest = digest;
		for (std::string &line : strings(c, "lines")) {
			question.summary.push_back(std::move(line));
		}
		question.arguments = wb::AskModel::lines_text(question.summary);
		if (question.kind == "provider")
			question.provider_card = provider_facts(c);
		if (question.kind == "portal")
			question.role = text_of(c, "role");
		gboolean by_program = FALSE, can_mute = TRUE;
		g_variant_lookup(c, "by_program", "b", &by_program);
		g_variant_lookup(c, "can_mute", "b", &can_mute);
		question.by_program = by_program;
		question.can_mute = can_mute;
		guint32 pause = 500;
		g_variant_lookup(c, "input_pause_ms", "u", &pause);
		double pause_ms = std::clamp<double>(pause, 100, 5000);
		uint32_t id = question.id;
		if (auto qu = snap->queue.lock())
			qu->post([question = std::move(question), pause_ms] {
				if (g_ac != nullptr)
					ask_enqueue(g_ac->server, question, pause_ms);
			});
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", id));
		return;
	}
	if (g_strcmp0(method, "RedeemActivation") == 0) {
		/* Whether this xdg-activation token was made from the user's own
		 * act, by this process: a click, a tap, Space or Enter from a real
		 * device, its event's serial the token's (the hub's ProposeRate:
		 * the user's own Review… isn't counted). Never while locked; each
		 * token once. */
		const char *token = nullptr;
		guint32 pid = 0;
		g_variant_get(params, "(&su)", &token, &pid);
		bool users = false;
		{
			std::lock_guard lock(snap->mutex);
			auto it = snap->user_tokens.find(token != nullptr ? token : "");
			if (it != snap->user_tokens.end() && it->second == static_cast<pid_t>(pid)) {
				users = !snap->locked && pid > 0;
				snap->user_tokens.erase(it);  /* (spent) */
			}
		}
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", users));
		return;
	}
	if (g_strcmp0(method, "SetOffers") == 0) {
		/* "asks": a(ss), id and label each (a label shown as text, never
		 * markup; at most a few dozen, each label bounded) */
		GVariant *raw = nullptr;
		g_variant_get(params, "(@a{sv})", &raw);
		wb::GVariantPtr offers(raw);
		std::vector<std::pair<std::string, std::string>> asks;
		GVariantIter *it_raw = nullptr;
		if (g_variant_lookup(offers.get(), "asks", "a(ss)", &it_raw)) {
			wb::GVariantIterPtr it(it_raw);
			const char *id = nullptr, *label = nullptr;
			while (asks.size() < 32 && g_variant_iter_next(it.get(), "(&s&s)", &id, &label))
				if (*id != '\0' && *label != '\0')
					asks.emplace_back(id, std::string(wb::whole_chars(label, 64)));
		}
		if (auto qu = snap->queue.lock())
			qu->post([asks = std::move(asks)]() mutable {
				if (g_ac != nullptr) {
					wlr_log(WLR_INFO, "wb-ask-offers %zu", asks.size());
					g_ac->asks = std::move(asks);
				}
			});
		g_dbus_method_invocation_return_value(invocation, nullptr);
		return;
	}
	if (g_strcmp0(method, "ListProviders") == 0) {
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
		{
			std::lock_guard lock(snap->mutex);
			for (const auto &[id, manifest] : snap->hosted)
				g_variant_builder_add(&b, "(ss)", id.c_str(), manifest.c_str());
		}
		g_dbus_method_invocation_return_value(invocation, g_variant_new("(a(ss))", &b));
		return;
	}
	if (g_strcmp0(method, "OpenProvider") == 0) {
		const char *id = nullptr;
		g_variant_get(params, "(&s)", &id);
		auto queue = snap->queue.lock();
		if (!queue) {
			g_dbus_method_invocation_return_dbus_error(invocation,
					"org.freedesktop.DBus.Error.Failed", "the compositor is going away");
			return;
		}
		GDBusMethodInvocation *held = invocation;  /* (as Capture's) */
		queue->post([held, id = std::string(id != nullptr ? id : "")] {
			open_provider_on_main(wb::GObjectPtr<GDBusMethodInvocation>(held), id);
		});
		return;
	}
	if (g_strcmp0(method, "Capture") == 0) {
		/* Read here; drawn on the main thread, answered from there with the
		 * memfd (GDBus answers from any thread). */
		GVariant *target_raw = nullptr, *options_raw = nullptr;
		g_variant_get(params, "(@a{sv}@a{sv})", &target_raw, &options_raw);
		wb::GVariantPtr target(target_raw), options(options_raw);
		const char *window = nullptr, *label = nullptr;
		g_variant_lookup(target.get(), "window", "&s", &window);
		g_variant_lookup(options.get(), "label", "&s", &label);
		guint32 max_size = kCaptureDefaultSize;
		g_variant_lookup(options.get(), "max_size", "u", &max_size);
		gboolean by_ask = FALSE;  /* (a call an ask's window grant covers) */
		g_variant_lookup(options.get(), "by_ask", "b", &by_ask);
		max_size = std::clamp<guint32>(max_size, kCaptureMinSize, kCaptureMaxSize);
		if (window == nullptr || *window == '\0') {
			g_dbus_method_invocation_return_dbus_error(invocation,
					"org.freedesktop.DBus.Error.InvalidArgs", "a window to capture (target \"window\")");
			return;
		}
		auto queue = snap->queue.lock();
		if (!queue) {
			g_dbus_method_invocation_return_dbus_error(invocation,
					"org.freedesktop.DBus.Error.Failed", "the compositor is going away");
			return;
		}
		/* (the handler's own reference, which answering consumes: taken
		 * over on the main thread; the queue's functions are copied, so a
		 * raw pointer, not a move-only holder) */
		GDBusMethodInvocation *held = invocation;
		queue->post([held, id = std::string(window), who = std::string(label != nullptr ? label : ""),
				max_size, by = static_cast<bool>(by_ask)] {
			capture_on_main(wb::GObjectPtr<GDBusMethodInvocation>(held), id, who, max_size, by);
		});
		return;
	}
	if (g_strcmp0(method, "UiRequest") == 0) {
		const char *conn = nullptr;
		GVariant *raw = nullptr;
		g_variant_get(params, "(&s@a{sv})", &conn, &raw);
		wb::GVariantPtr info(raw);
		gboolean open = TRUE;
		g_variant_lookup(info.get(), "open", "b", &open);
		guint32 pid = 0, pause = 500;
		g_variant_lookup(info.get(), "pid", "u", &pid);
		g_variant_lookup(info.get(), "input_pause_ms", "u", &pause);
		if (!open) {
			std::lock_guard lock(snap->mutex);
			snap->ui_procs.erase(conn);
			g_dbus_method_invocation_return_value(invocation, nullptr);
			return;
		}
		wb::ProcInfo p = pid > 1 ? wb::proc_info(static_cast<pid_t>(pid)) : wb::ProcInfo{};
		if (!p.found) {
			g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.DBus.Error.InvalidArgs",
					"no such process");
			return;
		}
		{
			std::lock_guard lock(snap->mutex);
			snap->ui_procs[conn] = Snapshot::UiProc{static_cast<pid_t>(pid), p.started,
					std::clamp<double>(pause, 100, 5000)};
		}
		g_dbus_method_invocation_return_value(invocation, nullptr);
		return;
	}
	if (g_strcmp0(method, "StopAssistants") == 0) {
		if (auto qu = snap->queue.lock())
			qu->post([] {
				if (g_ac != nullptr)
					agent_compositor_stop(g_ac->server);
			});
		g_dbus_method_invocation_return_value(invocation, nullptr);
		return;
	}
	if (g_strcmp0(method, "CloseQuestion") == 0) {
		guint32 id = 0;
		g_variant_get(params, "(u)", &id);
		if (auto qu = snap->queue.lock())
			qu->post([id] {
				if (g_ac != nullptr)
					ask_close(g_ac->server, id);
			});
		g_dbus_method_invocation_return_value(invocation, nullptr);
		return;
	}
	g_dbus_method_invocation_return_dbus_error(invocation,
			"org.freedesktop.DBus.Error.NotSupported",
			"not supported by this version of the compositor");
}

GVariant *on_get(GDBusConnection *, const char *, const char *, const char *,
		const char *prop, GError **error, gpointer data) {
	auto *snap = static_cast<Snapshot *>(data);
	std::lock_guard lock(snap->mutex);
	if (g_strcmp0(prop, "version") == 0)
		return g_variant_new_uint32(kVersion);
	if (g_strcmp0(prop, "Locked") == 0)
		return bool_prop(snap->locked);
	if (g_strcmp0(prop, "Away") == 0)
		return bool_prop(snap->away);
	if (g_strcmp0(prop, "AssistantsStopped") == 0)
		return bool_prop(snap->stopped);
	if (g_strcmp0(prop, "Busy") == 0)
		return bool_prop(snap->busy);
	g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return nullptr;
}

void log_on_main(const std::shared_ptr<Conn> &c, std::string text, enum wlr_log_importance level) {
	if (auto q = c->queue.lock())
		q->post([text = std::move(text), level] {
			_wlr_log(level, "agent tools: %s", text.c_str());
		});
}

/* On the GLib thread: the connection made (or failed); its object
 * registered, its closing watched. */
void on_connected(GObject *, GAsyncResult *res, gpointer data) {
	std::unique_ptr<std::shared_ptr<Conn>> holder(static_cast<std::shared_ptr<Conn> *>(data));
	std::shared_ptr<Conn> c = *holder;
	wb::GErrorPtr err;
	wb::GObjectPtr<GDBusConnection> made(g_dbus_connection_new_finish(res, wb::out_ptr(err)));
	if (!made) {
		if (!g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED))
			log_on_main(c, std::string("the hub's connection failed: ") + err->message, WLR_ERROR);
		return;
	}
	if (g_cancellable_is_cancelled(c->cancel.get())) {  /* finished meanwhile */
		g_dbus_connection_close_sync(made.get(), nullptr, nullptr);
		return;
	}
	c->conn = std::move(made);
	GDBusConnection *conn = c->conn.get();
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(kAgentCompositorXml, wb::out_ptr(err));
	if (node == nullptr) {
		log_on_main(c, std::string("the interface's description: ") + err->message, WLR_ERROR);
	} else {
		static const GDBusInterfaceVTable vtable = {on_method, on_get, nullptr, {nullptr}};
		c->registration = g_dbus_connection_register_object(conn, kPath, node->interfaces[0],
				&vtable, c->snap.get(), nullptr, nullptr);
		g_dbus_node_info_unref(node);
	}
	auto *closed_data = new std::weak_ptr<Conn>(c);
	g_signal_connect_data(conn, "closed", G_CALLBACK(+[](GDBusConnection *, gboolean, GError *,
			gpointer d) {
		auto c = static_cast<std::weak_ptr<Conn> *>(d)->lock();
		if (!c || g_cancellable_is_cancelled(c->cancel.get()))
			return;  /* (closed by us) */
		if (auto q = c->queue.lock())
			q->post(c->on_closed);
	}), closed_data, [](gpointer d, GClosure *) {
		delete static_cast<std::weak_ptr<Conn> *>(d);
	}, GConnectFlags(0));
	{
		std::lock_guard lock(c->snap->mutex);
		c->snap->conn.reset(wb::ref(conn));
	}
	/* Only now: a hub calling the moment it's connected finds the object
	 * there (messages wait until this). */
	g_dbus_connection_start_message_processing(conn);
}

/* On the GLib thread: start the connection over our end of the socket. */
void connect_hub(const std::shared_ptr<Conn> &c, int fd) {
	wb::GErrorPtr err;
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(fd, wb::out_ptr(err)));
	if (!sock) {
		close(fd);
		log_on_main(c, std::string("the hub's socket: ") + err->message, WLR_ERROR);
		return;
	}
	wb::GObjectPtr<GSocketConnection> stream(g_socket_connection_factory_create_connection(sock.get()));
	wb::GCharPtr guid(g_dbus_generate_guid());
	/* Asynchronous: a hub slow to authenticate never holds the thread
	 * everything GLib in Waybox shares. */
	g_dbus_connection_new(G_IO_STREAM(stream.get()), guid.get(),
			GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER |
					G_DBUS_CONNECTION_FLAGS_DELAY_MESSAGE_PROCESSING),
			nullptr, c->cancel.get(), on_connected,
			new std::shared_ptr<Conn>(c));
}

/* On the GLib thread: the connection ended. */
void disconnect_hub(const std::shared_ptr<Conn> &c) {
	g_cancellable_cancel(c->cancel.get());
	{
		std::lock_guard lock(c->snap->mutex);
		c->snap->conn.reset();
	}
	if (c->conn) {
		if (c->registration != 0)
			g_dbus_connection_unregister_object(c->conn.get(), c->registration);
		g_dbus_connection_close_sync(c->conn.get(), nullptr, nullptr);
		c->conn.reset();
	}
}

void emit_changed(Snapshot *snap, const char *name, bool value) {
	auto conn = snap->connection();
	if (!conn)
		return;
	GVariantBuilder changed;
	g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&changed, "{sv}", name, bool_prop(value));
	/* (Emitting is thread-safe: GDBus sends from its own thread.) */
	g_dbus_connection_emit_signal(conn.get(), nullptr, kPath, "org.freedesktop.DBus.Properties",
			"PropertiesChanged", g_variant_new("(sa{sv}as)", kIface, &changed, nullptr),
			nullptr);
}

}  // namespace

namespace {

/* The most of a settings file that's read (a regular file: a FIFO there
 * would hold up the compositor). */
constexpr size_t kMaxSettings = 1024 * 1024;

/* Agent tools are on: Enabled= in the spec's settings.ini, the first file
 * that sets it (the user's, then the system's: key by key, as every
 * setting there). A file that can't be read: off, as nothing says
 * otherwise for certain. */
bool agent_tools_enabled() {
	const wb::AgentSettingsFiles files = wb::agent_settings_files();
	if (!files.ignored.empty())  /* (said here too: the hub may not run) */
		wlr_log(WLR_INFO, "agent tools: the user's settings.ini is ignored: %s", files.ignored.c_str());
	for (const std::string &path : files.by_preference()) {
		auto text = wb::read_regular_file(path, kMaxSettings);
		std::error_code ec;
		if (!text && !std::filesystem::exists(path, ec) && !ec)
			continue;
		wb::GKeyFilePtr kf(g_key_file_new());
		wb::GErrorPtr err;
		if (!text || !g_key_file_load_from_data(kf.get(), text->data(), text->size(), G_KEY_FILE_NONE,
				wb::out_ptr(err))) {
			wlr_log(WLR_ERROR, "agent tools: %s: %s", path.c_str(),
					err ? err->message : "no regular file, or it can't be read");
			return false;
		}
		if (g_key_file_has_key(kf.get(), "Agent Tools", "Enabled", nullptr))
			return g_key_file_get_boolean(kf.get(), "Agent Tools", "Enabled", nullptr);
	}
	return false;
}

/* StopKey= ("Super+Escape": modifiers, then a key's name), the first file
 * that sets it (the user's, then the system's). A key it can't read: the
 * default, said in the log (never no stop key at all). */
void read_stop_key(AgentCompositor *ac) {
	std::string spec = "Super+Escape";
	for (const std::string &path : wb::agent_settings_files().by_preference()) {
		wb::GKeyFilePtr kf(g_key_file_new());
		wb::GCharPtr v;
		auto text = wb::read_regular_file(path, kMaxSettings);
		if (text && g_key_file_load_from_data(kf.get(), text->data(), text->size(), G_KEY_FILE_NONE, nullptr))
			v.reset(g_key_file_get_string(kf.get(), "Agent Tools", "StopKey", nullptr));
		if (v) {
			spec = v.get();
			break;
		}
	}
	uint32_t mods = 0;
	xkb_keysym_t sym = XKB_KEY_NoSymbol;
	size_t start = 0;
	while (start <= spec.size()) {
		size_t plus = spec.find('+', start);
		std::string part = spec.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
		start = plus == std::string::npos ? spec.size() + 1 : plus + 1;
		if (plus == std::string::npos) {
			sym = xkb_keysym_from_name(part.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
			break;
		}
		if (part == "Super" || part == "Logo" || part == "Mod4")
			mods |= WLR_MODIFIER_LOGO;
		else if (part == "Ctrl" || part == "Control")
			mods |= WLR_MODIFIER_CTRL;
		else if (part == "Alt" || part == "Mod1")
			mods |= WLR_MODIFIER_ALT;
		else if (part == "Shift")
			mods |= WLR_MODIFIER_SHIFT;
		else
			sym = XKB_KEY_NoSymbol, start = spec.size() + 1;
	}
	/* (one with no modifier would take a key people type) */
	if (sym == XKB_KEY_NoSymbol || mods == 0) {
		wlr_log(WLR_ERROR, "agent tools: StopKey=%s isn't a key with modifiers: Super+Escape instead",
				spec.c_str());
		ac->stop_mods = WLR_MODIFIER_LOGO;
		ac->stop_sym = XKB_KEY_Escape;
		ac->stop_name = "Super+Escape";
		return;
	}
	ac->stop_mods = mods;
	ac->stop_sym = xkb_keysym_to_lower(sym);
	ac->stop_name = spec;
}

/* What to run as the hub, when agent tools are on: waybox-agent-hub, or
 * the program WAYBOX_AGENT_HUB names (a stand-in, for tests). */
std::string hub_command() {
	if (!agent_tools_enabled())
		return {};
	const char *hub = getenv("WAYBOX_AGENT_HUB");
	if (hub != nullptr && *hub != '\0')
		return hub;
	return wb::GCharPtr(g_shell_quote(WB_AGENT_HUB)).get();
}

void hub_lost(AgentCompositor *ac);

/* Starts a hub, with a connection of its own. */
void start_hub(AgentCompositor *ac) {
	/* Everything the child needs, made before fork: between fork and exec
	 * only async-signal-safe calls (Waybox has threads). */
	std::vector<std::string> env_store;
	for (char **e = environ; *e != nullptr; ++e)
		if (std::string(*e).rfind("AGENT_COMPOSITOR_FD=", 0) != 0 &&
				std::string(*e).rfind("AGENT_COMPOSITOR_TOOLS_FD=", 0) != 0)
			env_store.emplace_back(*e);
	env_store.emplace_back("AGENT_COMPOSITOR_FD=3");
	env_store.emplace_back("AGENT_COMPOSITOR_TOOLS_FD=4");
	std::vector<char *> envp;
	for (auto &e : env_store)
		envp.push_back(e.data());
	envp.push_back(nullptr);
	const char *argv[] = {"sh", "-c", ac->command.c_str(), nullptr};
	/* Two sockets: the compositor interface (fd 3) and the compositor's
	 * tools (fd 4). */
	int sv[2], tv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
		wlr_log_errno(WLR_ERROR, "agent tools: socketpair");
		return;
	}
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, tv) != 0) {
		wlr_log_errno(WLR_ERROR, "agent tools: socketpair");
		close(sv[0]);
		close(sv[1]);
		return;
	}
	pid_t pid = fork();
	if (pid < 0) {
		wlr_log_errno(WLR_ERROR, "agent tools: fork");
		close(sv[0]);
		close(sv[1]);
		close(tv[0]);
		close(tv[1]);
		return;
	}
	if (pid == 0) {
		/* The hub: its end as fd 3, named in its environment. */
		setpgid(0, 0);
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, nullptr);
		/* Out of the way first (either could be 3 or 4), then into
		 * place: dup2's copies aren't close-on-exec. */
		int a = fcntl(sv[1], F_DUPFD_CLOEXEC, 10);
		int b = fcntl(tv[1], F_DUPFD_CLOEXEC, 10);
		if (a < 0 || b < 0 || dup2(a, 3) < 0 || dup2(b, 4) < 0)
			_exit(127);
		execve("/bin/sh", const_cast<char *const *>(argv), envp.data());
		_exit(127);
	}
	setpgid(pid, pid);
	close(sv[1]);
	close(tv[1]);
	ac->hub = pid;
	refresh_indicator(ac);
	agent_tools_provider_stop(ac->tools);
	ac->tools = agent_tools_provider_start(ac->server, tv[0]);
	auto c = std::make_shared<Conn>();
	c->snap = ac->snap;
	c->queue = ac->server->main_queue;
	/* The hub closing its connection ends it: a hub without one is no
	 * use, and its exit is then a crash like any other. */
	std::weak_ptr<Conn> weak = c;
	c->on_closed = [ac, weak] {
		auto c = weak.lock();
		if (c && g_ac == ac && ac->conn == c && ac->hub > 0) {
			wlr_log(WLR_ERROR, "agent tools: the hub closed its connection");
			kill(-ac->hub, SIGTERM);
		}
	};
	ac->conn = c;
	int fd = sv[0];
	ac->server->glib->post([c, fd] { connect_hub(c, fd); });
	wlr_log(WLR_INFO, "agent tools: started the hub (%d)", static_cast<int>(pid));
}

/* The current connection ended on the GLib thread (waited for, when
 * `wait`: nothing of it outlives the call). */
void end_conn(AgentCompositor *ac, bool wait) {
	agent_tools_provider_stop(ac->tools);
	ac->tools = nullptr;
	agent_tools_hosted_close_all();
	/* (its questions go with it: no one to answer to; the compositor's own
	 * cards too, so each may be shown again) */
	ask_finish(ac->server);
	ac->resume_asked = false;
	ac->pending_private.reset();
	if (!ac->conn)
		return;
	std::shared_ptr<Conn> c = std::move(ac->conn);
	ac->asks.clear();  /* (a hub gone offers nothing) */
	if (!wait) {
		ac->server->glib->post([c] { disconnect_hub(c); });
		return;
	}
	std::latch ended(1);
	ac->server->glib->post([c, &ended] {
		disconnect_hub(c);
		ended.count_down();
	});
	ended.wait();
}

/* Waits up to `ms` for the hub to exit; true once it has (reaped). */
bool hub_exited_within(AgentCompositor *ac, int ms) {
	for (int i = 0; ac->hub > 0 && i <= ms / 10; ++i) {
		if (waitpid(ac->hub, nullptr, WNOHANG) == ac->hub) {
			ac->hub = -1;
			return true;
		}
		usleep(10000);
	}
	return ac->hub <= 0;
}

/* Ends the hub on purpose: its socket closes, and it ends by itself; one
 * that doesn't, within a moment, is ended (its process group: what it
 * started too), and reaped. */
void stop_hub(AgentCompositor *ac) {
	end_conn(ac, true);
	if (ac->hub <= 0)
		return;
	if (!hub_exited_within(ac, 500)) {
		kill(-ac->hub, SIGTERM);
		if (!hub_exited_within(ac, 500)) {
			kill(-ac->hub, SIGKILL);
			waitpid(ac->hub, nullptr, 0);
			ac->hub = -1;
		}
	}
}

wb::Task<void> restart_after(AgentCompositor *ac, std::chrono::milliseconds delay) {
	co_await wb::sleep_for(*ac->server->main_sched, delay);
	/* (Only while `ac` lives: its scope's task.) */
	if (ac->hub <= 0 && !ac->given_up)
		start_hub(ac);
}

/* The hub exited, not asked to: restarted after a growing delay, unless
 * it crashed HubRestarts times within a minute. */
void hub_lost(AgentCompositor *ac) {
	end_conn(ac, false);
	auto now = std::chrono::steady_clock::now();
	ac->crashes.push_back(now);
	while (!ac->crashes.empty() && now - ac->crashes.front() > kHubRestartWindow)
		ac->crashes.pop_front();
	if (ac->crashes.size() >= kHubRestarts) {
		ac->given_up = true;
		wlr_log(WLR_ERROR, "agent tools: the hub crashed %zu times within %llds; not restarting "
				"it until agent tools are reconfigured", ac->crashes.size(),
				static_cast<long long>(kHubRestartWindow.count()));
		return;
	}
	auto delay = kHubRestartDelay * (1 << (ac->crashes.size() - 1));
	wlr_log(WLR_INFO, "agent tools: restarting the hub in %lld ms",
			static_cast<long long>(delay.count()));
	ac->restarts.spawn(restart_after(ac, delay));
}

}  // namespace

bool agent_compositor_ui_window(struct wb_server *, struct wb_toplevel *toplevel, double *pause_ms) {
	if (g_ac == nullptr)
		return false;
	uid_t uid;
	pid_t pid = view_pid(toplevel, &uid);
#if WLR_HAS_XWAYLAND
	/* An X11 window: its connection's process as the X server knows it
	 * (XRes). view_pid won't give it, since it grants by it, and ssh -X's
	 * windows all come from its proxy; here it only takes away (no focus,
	 * a ring, input paused), and the proxy is never a UI provider. Where
	 * the server doesn't say (FreeBSD's), it's never agent UI. */
	if (toplevel->kind == wb_view_kind::Xwayland && toplevel->xsurface != nullptr)
		pid = toplevel->xsurface->pid;
#endif
	if (pid <= 1)
		return false;
	std::optional<Snapshot::UiProc> found;
	{
		std::lock_guard lock(g_ac->snap->mutex);
		for (const auto &[conn, p] : g_ac->snap->ui_procs)
			if (p.pid == pid)
				found = p;
	}
	if (!found)
		return false;
	/* (the same process, not one that has its pid since) */
	wb::ProcInfo now = wb::proc_info(pid);
	if (!now.found || (found->started != 0 && std::abs(now.started - found->started) > 0.05))
		return false;
	*pause_ms = found->pause_ms;
	return true;
}

/* The providers it hosts now, for ListProviders. */
static void set_hosted(AgentCompositor *ac) {
	std::vector<std::pair<std::string, std::string>> hosted;
	for (ScriptToolProvider &p : script_tool_providers())
		hosted.emplace_back(std::move(p.id), std::move(p.manifest));
	std::lock_guard lock(ac->snap->mutex);
	ac->snap->hosted = std::move(hosted);
}

void agent_compositor_init(struct wb_server *server) {
	if (g_ac != nullptr)
		return;
	std::string command = hub_command();
	if (command.empty())
		return;
	auto *ac = new AgentCompositor;
	ac->server = server;
	ac->command = std::move(command);
	ac->snap->queue = server->main_queue;
	{
		std::lock_guard lock(ac->snap->mutex);
		ac->snap->locked = session_locked(server);
		ac->snap->away = ac->snap->locked;
	}
	g_ac = ac;
	set_hosted(ac);
	/* Tokens made from the user's own act: kept for RedeemActivation. */
	if (server->xdg_activation != nullptr)
		ac->new_token.connect(&server->xdg_activation->events.new_token, [ac](void *data) {
			auto *token = static_cast<struct wlr_xdg_activation_token_v1 *>(data);
			if (token->seat == nullptr || token->surface == nullptr)
				return;
			struct wl_client *client = wl_resource_get_client(token->surface->resource);
			auto act = ac->acts.find(client);
			if (act == ac->acts.end() || act->second != token->serial)
				return;
			ac->acts.erase(act);  /* (one token per act) */
			pid_t pid = -1;
			wl_client_get_credentials(client, &pid, nullptr, nullptr);
			std::string name = wlr_xdg_activation_token_v1_get_name(token);
			{
				std::lock_guard lock(ac->snap->mutex);
				ac->snap->user_tokens[name] = pid;
			}
			/* (gone with the token: used, or timed out) */
			struct Watch {
				wb::Listener destroy;
				std::string name;
				std::weak_ptr<Snapshot> snap;
			};
			auto *w = new Watch{{}, name, ac->snap};
			w->destroy.connect(&token->events.destroy, [w](void *) {
				if (auto snap = w->snap.lock()) {
					std::lock_guard lock(snap->mutex);
					snap->user_tokens.erase(w->name);
				}
				delete w;
			});
		});
	read_stop_key(ac);
	start_hub(ac);
	refresh_indicator(ac);
}

static void emit_signal(const char *name, GVariant *args);

void agent_compositor_providers_changed(struct wb_server *) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	set_hosted(ac);
	/* (their Lua is gone: the hub opens the approved ones again, as they
	 * are now) */
	agent_tools_hosted_close_all();
	emit_signal("ProvidersChanged", nullptr);
}

void agent_compositor_finish(struct wb_server *) {
	/* (their end not waited for: turning agent tools off mustn't stall
	 * the compositor) */
	end_commands("agent tools off");
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	g_ac = nullptr;
	stop_hub(ac);
	delete ac;  /* (a restart waiting its delay is dropped with it) */
}

void agent_compositor_exit(struct wb_server *) {
	/* (the one place their end is waited for, a bounded moment) */
	delete g_commands;
	g_commands = nullptr;
}

void agent_compositor_reconfigure(struct wb_server *server) {
	std::string command = hub_command();
	AgentCompositor *ac = g_ac;
	if (command.empty()) {
		if (ac != nullptr)
			wlr_log(WLR_INFO, "agent tools: turned off");
		agent_compositor_finish(server);
		return;
	}
	if (ac == nullptr) {
		agent_compositor_init(server);
		return;
	}
	/* On, and staying on: a hub given up on gets another go; a changed
	 * command takes effect with the next start. */
	ac->command = std::move(command);
	read_stop_key(ac);
	if (ac->given_up) {
		ac->given_up = false;
		ac->crashes.clear();
		if (ac->hub <= 0)
			start_hub(ac);
	}
	refresh_indicator(ac);
}

static void emit_signal(const char *name, GVariant *args) {
	AgentCompositor *ac = g_ac;
	auto conn = ac != nullptr ? ac->snap->connection() : wb::GObjectPtr<GDBusConnection>();
	if (!conn) {
		if (args != nullptr)
			wb::GVariantPtr(g_variant_ref_sink(args));  /* (a floating one: dropped) */
		return;
	}
	/* (thread-safe: GDBus sends from its own thread) */
	g_dbus_connection_emit_signal(conn.get(), nullptr, kPath, kIface, name, args, nullptr);
}

void agent_compositor_answered(struct wb_server *, uint32_t id, const std::string &answer,
		uint32_t timed_for, const char *closed, int64_t keep_for) {
	GVariantBuilder d;
	g_variant_builder_init(&d, G_VARIANT_TYPE("a{sv}"));
	/* (deny, and keep denying: that long, or the session) */
	if (answer == "deny" && keep_for >= 0) {
		g_variant_builder_add(&d, "{sv}", "stop_asking", g_variant_new_boolean(TRUE));
		if (keep_for > 0)
			g_variant_builder_add(&d, "{sv}", "stop_until",
					g_variant_new_int64(static_cast<gint64>(time(nullptr)) + keep_for));
	}
	if (answer == "timed")
		g_variant_builder_add(&d, "{sv}", "until",
				g_variant_new_int64(static_cast<gint64>(time(nullptr)) + timed_for));
	if (closed != nullptr)
		g_variant_builder_add(&d, "{sv}", "closed", g_variant_new_string(closed));
	emit_signal("Answered", g_variant_new("(usa{sv})", id, answer.c_str(), &d));
}

void agent_compositor_confirmed(struct wb_server *, uint32_t id, bool yes, const char *closed,
		int64_t mute_for) {
	GVariantBuilder d;
	g_variant_builder_init(&d, G_VARIANT_TYPE("a{sv}"));
	if (!yes && mute_for > 0)
		g_variant_builder_add(&d, "{sv}", "mute_until",
				g_variant_new_int64(static_cast<gint64>(time(nullptr)) + mute_for));
	if (closed != nullptr)
		g_variant_builder_add(&d, "{sv}", "closed", g_variant_new_string(closed));
	emit_signal("Confirmed", g_variant_new("(uba{sv})", id, yes, &d));
}

namespace {

/* Resuming raises power again, so the user confirms it, on a card of the
 * compositor's own (never while locked: the card waits). */
void ask_resume(AgentCompositor *ac, bool proposed) {
	if (ac->resume_asked)
		return;
	ac->resume_asked = true;
	wb::AskQuestion q;
	q.local = true;
	q.confirm = true;
	q.kind = "resume";
	q.summary = {"what the agent tools settings let them do", "questions, where those ask"};
	/* Asked for by a program (a surface's Propose), not the user's key or
	 * click: the card says so (the program may be the stopped assistant). */
	if (proposed)
		q.reason = "A program asked to show this. If you didn't ask, choose Stay Stopped.";
	q.arguments = wb::AskModel::lines_text(q.summary);
	ask_enqueue(ac->server, std::move(q), 500);
}

}  // namespace

void agent_compositor_stop(struct wb_server *server) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	{
		std::lock_guard lock(ac->snap->mutex);
		if (ac->snap->stopped)
			return;
		ac->snap->stopped = true;
	}
	/* (a private window shared for an ask: asked again after this) */
	ac->shared_private.clear();
	ac->pending_private.reset();
	wlr_log(WLR_INFO, "wb-agents stopped");
	emit_changed(ac->snap.get(), "AssistantsStopped", true);
	end_commands("stopped");
	ask_drop_hubs(server, "stopped");
	ask_drop_local(server, "ask_private", "stopped");  /* (its click went with the stop) */
	emit_signal("Stopped", nullptr);
	refresh_indicator(ac);
}

bool agent_compositor_stop_key(struct wb_server *server, uint32_t modifiers, uint32_t keysym) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr || xkb_keysym_to_lower(keysym) != ac->stop_sym)
		return false;
	uint32_t relevant = WLR_MODIFIER_LOGO | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_SHIFT;
	if ((modifiers & relevant) != ac->stop_mods)
		return false;
	bool stopped;
	{
		std::lock_guard lock(ac->snap->mutex);
		stopped = ac->snap->stopped;
	}
	if (!stopped) {
		agent_compositor_stop(server);
		return true;
	}
	ask_resume(ac, false);
	return true;
}

std::vector<std::pair<std::string, std::string>> agent_compositor_asks(struct wb_server *) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr || !ac->conn)
		return {};
	{
		std::lock_guard lock(ac->snap->mutex);
		if (ac->snap->stopped)
			return {};  /* (stopped: nothing asked until resumed) */
	}
	return ac->asks;
}

namespace {

void emit_ask_about(const std::string &window, const std::string &ask, const std::string &app_id) {
	wlr_log(WLR_INFO, "wb-ask-about %s %s", window.c_str(), ask.c_str());
	GVariantBuilder details;
	g_variant_builder_init(&details, G_VARIANT_TYPE("a{sv}"));
	/* (its own app id, untrusted: it names the window in the question) */
	g_variant_builder_add(&details, "{sv}", "app_id", g_variant_new_string(app_id.c_str()));
	emit_signal("AskAbout", g_variant_new("(ssa{sv})", window.c_str(), ask.c_str(), &details));
}

/* The agent settings' files, the user's first: AskPrivate= is read from
 * the first that says it (app ids, ;-separated, or "any"). */
std::string ask_private_setting() {
	for (const std::string &path : wb::agent_settings_files().by_preference())
		if (auto text = wb::read_regular_file(path, kMaxSettings))
			if (auto v = wb::ini::Document::parse(*text).get("Agent Tools", "AskPrivate"))
				return *v;
	return {};
}

bool ask_private_allowed(const std::string &app_id) {
	std::string list = ask_private_setting();
	for (auto part : list | std::views::split(';')) {
		std::string_view v(part.begin(), part.end());
		if (v == "any" || (!app_id.empty() && v == app_id))
			return true;
	}
	return false;
}

/* The user's settings with AskPrivate= set, the rest as it is (its other
 * lines, one that means nothing here included). "" if done, else why not:
 * a file that's there but can't be read isn't replaced, one that doesn't
 * count isn't written. */
std::string write_ask_private(const std::string &value) {
	namespace fs = std::filesystem;
	const wb::AgentSettingsFiles files = wb::agent_settings_files();
	if (files.user.empty())
		return "your settings are ignored here: " + files.ignored;
	const fs::path path = files.user;
	std::error_code ec;
	fs::path target = path;
	if (fs::is_symlink(path, ec)) {  /* (a link stays one: its file is written) */
		target = fs::canonical(path, ec);
		if (ec)
			return path.string() + " is a link to nothing that exists";
	}
	auto text = wb::read_regular_file(target.string(), kMaxSettings);
	if (!text && fs::status(target, ec).type() != fs::file_type::not_found)
		return path.string() + " can't be read";
	mode_t mode = 0600;
	struct stat st;
	if (text && stat(target.c_str(), &st) == 0)
		mode = st.st_mode & 07777;
	if (!text)
		g_mkdir_with_parents(target.parent_path().c_str(), 0700);
	auto doc = wb::ini::Document::parse(text.value_or(""));
	doc.set("Agent Tools", "AskPrivate", value);
	std::string error;
	if (!wb::write_file_atomic(target.string(), doc.text(), &error, mode))
		return path.string() + ": " + error;
	return {};
}

/* "Don't ask again", kept in the user's settings (an app id the window
 * gave: only an id's characters). */
void remember_ask_private(struct wb_server *server, const std::string &what) {
	if (what.empty() || what.find_first_not_of(
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos)
		return;
	/* (added to those in force, the system's included: the user's key
	 * stands in for it) */
	std::string now = ask_private_setting();
	if (what == "any")
		now = "any";
	else if (!ask_private_allowed(what))
		now += (now.empty() ? "" : ";") + what;
	if (std::string why = write_ask_private(now); !why.empty()) {
		wlr_log(WLR_ERROR, "agent tools: \"don't ask again\" not kept: %s", why.c_str());
		wb_tell_user(server, "Waybox will ask again about private windows",
				"The answer couldn't be kept: " + why);
		return;
	}
	wlr_log(WLR_INFO, "wb-ask-private remembered %s", what.c_str());
}

}  // namespace

void agent_compositor_ask_about(struct wb_server *server, struct wb_toplevel *t, const std::string &ask) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr || t == nullptr || t->foreign_toplevel_handle == nullptr ||
			std::ranges::none_of(ac->asks, [&](const auto &a) { return a.first == ask; }))
		return;  /* (only an ask offered, for a window with an id) */
	std::string window = t->foreign_toplevel_handle->identifier;
	const char *raw_app = view_app_id(t);
	std::string app_id = raw_app ? raw_app : "";
	wb::PrivateBy by = wb::window_private_by(server, t);
	if (by == wb::PrivateBy::None) {
		emit_ask_about(window, ask, app_id);
		return;
	}
	if (ask_private_allowed(app_id)) {  /* (the user said not to ask again) */
		ac->shared_private.insert(window);
		emit_ask_about(window, ask, app_id);
		return;
	}
	/* A private window: the user's informed choice first, on a card of the
	 * compositor's own (one at a time). */
	if (ac->pending_private)
		return;
	ac->pending_private = AgentCompositor::PendingAsk{window, ask, app_id};
	std::string label;
	for (const auto &[id, l] : ac->asks)
		if (id == ask)
			label = l;
	wb::AskQuestion q;
	q.local = true;
	q.kind = "ask_private";
	q.reason = by == wb::PrivateBy::Rule ? "Your window rule keeps this window from assistants."
			: "The app asks to be kept from assistants (its desktop file).";
	q.summary = {"Ask: " + label, "Window: " + (app_id.empty() ? std::string("(no app id)")
			: "\"" + app_id + "\" (as the app calls itself)")};
	q.arguments = wb::AskModel::lines_text(q.summary);
	/* (not asking again is a setting of the user's: not offered where
	 * theirs don't count; the card says so) */
	q.scopes = {"once"};
	if (wb::agent_settings_files().ignored.empty())
		q.scopes.insert(q.scopes.end(), {"session", "timed"});
	wlr_log(WLR_INFO, "wb-ask-private shown %s %s", window.c_str(), ask.c_str());
	ask_enqueue(server, q, 500);
}

void agent_compositor_propose_resume(struct wb_server *) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	bool stopped;
	{
		std::lock_guard lock(ac->snap->mutex);
		stopped = ac->snap->stopped;
	}
	if (stopped)
		ask_resume(ac, true);  /* (not stopped: nothing to resume) */
}

bool agent_compositor_indicator_press(struct wb_server *, double x, double y) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr || ac->indicator == nullptr || !ac->indicator->hit(x, y))
		return false;
	if (ac->indicator->state() == wb::AgentIndicator::State::Stopped)
		ask_resume(ac, false);
	return true;  /* (taken either way: it's the compositor's own) */
}

void agent_compositor_outputs_changed(struct wb_server *) {
	if (g_ac != nullptr && g_ac->indicator != nullptr)
		g_ac->indicator->relayout();
}

void agent_compositor_local_answer(struct wb_server *server, const std::string &kind,
		const std::string &answer) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	if (kind == "ask_private") {
		auto pending = std::exchange(ac->pending_private, std::nullopt);
		wlr_log(WLR_INFO, "wb-ask-private answered %s", answer.c_str());
		if (!pending || (answer != "once" && answer != "session" && answer != "timed"))
			return;
		if (answer == "session")
			remember_ask_private(server, pending->app_id);
		else if (answer == "timed")
			remember_ask_private(server, "any");
		ac->shared_private.insert(pending->window);
		emit_ask_about(pending->window, pending->ask, pending->app_id);
		return;
	}
	if (kind != "resume")
		return;
	bool yes = answer == "yes";
	ac->resume_asked = false;
	if (!yes)
		return;
	{
		std::lock_guard lock(ac->snap->mutex);
		ac->snap->stopped = false;
	}
	wlr_log(WLR_INFO, "wb-agents resumed");
	emit_changed(ac->snap.get(), "AssistantsStopped", false);
	emit_signal("Resumed", nullptr);
	refresh_indicator(ac);
}

void agent_compositor_physical_act(struct wb_server *, uint32_t serial, struct wl_client *client) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr || client == nullptr || serial == 0)
		return;
	/* (the last one counts; clients long gone forgotten now and then:
	 * serials only grow, so a stale one never matches anyway) */
	if (ac->acts.size() >= 256)
		ac->acts.clear();
	ac->acts[client] = serial;
}

void agent_compositor_busy_changed(struct wb_server *, bool busy) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	{
		std::lock_guard lock(ac->snap->mutex);
		ac->snap->busy = busy;
	}
	emit_changed(ac->snap.get(), "Busy", busy);
}

void agent_compositor_state_changed(struct wb_server *server) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return;
	bool locked = session_locked(server);
	bool away = locked;  /* (idle past AwayAfter comes with the idle rules) */
	bool was_locked, was_away;
	{
		std::lock_guard lock(ac->snap->mutex);
		was_locked = ac->snap->locked;
		was_away = ac->snap->away;
		ac->snap->locked = locked;
		ac->snap->away = away;
	}
	if (locked != was_locked)
		emit_changed(ac->snap.get(), "Locked", locked);
	/* Locked: every question closed, denied (no one can answer one). */
	if (locked && !was_locked)
		ask_close_all(server, "locked");
	else
		ask_update(server);
	if (away != was_away)
		emit_changed(ac->snap.get(), "Away", away);
}

pid_t agent_compositor_run_command(struct wb_server *, const std::string &command) {
	AgentCompositor *ac = g_ac;
	if (ac == nullptr)
		return -1;
	{
		std::lock_guard lock(ac->snap->mutex);
		if (ac->snap->stopped)
			return -1;
	}
	if (g_commands == nullptr)
		g_commands = new wb::ProcessGroups(ac->server->wl_event_loop);
	pid_t pid = g_commands->spawn(command);
	if (pid > 0)
		wlr_log(WLR_INFO, "wb-agents command %d", pid);
	return pid;
}

void agent_compositor_reap(struct wb_server *) {
	if (g_commands != nullptr)
		g_commands->reap();  /* (agent tools on or not: what's still ending) */
	AgentCompositor *ac = g_ac;
	if (ac == nullptr || ac->hub <= 0)
		return;
	int status = 0;
	if (waitpid(ac->hub, &status, WNOHANG) == ac->hub) {
		if (WIFSIGNALED(status))
			wlr_log(WLR_ERROR, "agent tools: the hub was ended by signal %d", WTERMSIG(status));
		else
			wlr_log(WLR_ERROR, "agent tools: the hub exited (status %d)", WEXITSTATUS(status));
		ac->hub = -1;
		hub_lost(ac);
		refresh_indicator(ac);
	}
}
