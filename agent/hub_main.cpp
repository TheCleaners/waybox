/*
 * waybox-agent-hub: the agent hub (doc/agent-tools.md), started and
 * supervised by the compositor, which hands it the compositor interface
 * (org.freedesktop.AgentCompositor1) as a socket at launch: fd
 * AGENT_COMPOSITOR_FD, peer-to-peer D-Bus.
 *
 * So far: Hello, the state the compositor shares (locked, away, stopped)
 * and its changes, the hub's runtime folder, and the agent socket there
 * (agents.hpp), every agent at "safe" with no tools yet. It ends when the
 * compositor's connection closes. Providers and tools come with the steps
 * that bring them.
 */
#include <gio/gio.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdlib>
#include <string>
#include <vector>

#include "say.hpp"
#include "waybox/glib_ptr.hpp"
#include "agents.hpp"
#include "ask_hub.hpp"
#include "audit.hpp"
#include "calls.hpp"
#include "compositor_link.hpp"
#include "levels.hpp"
#include "settings.hpp"
#include "bindings.hpp"
#include "hub_state.hpp"
#include "portal.hpp"
#include "providers.hpp"
#include "tunables.hpp"

using wb::agent::say;

namespace {

constexpr const char *kPath = "/org/freedesktop/AgentCompositor1";
constexpr const char *kIface = "org.freedesktop.AgentCompositor1";
constexpr guint32 kVersion = 1;
constexpr int kCallTimeoutMs = 5000;

struct Hub {
	GMainLoop *loop = nullptr;
	wb::GObjectPtr<GDBusConnection> compositor;
	bool locked = false, away = false, stopped = false;
	std::string provider;  /* the compositor's tools' manifest, from Hello */
	bool capture = false, indicator = false, window_menu = false;  /* what it supports, from Hello */
	bool agent_ui = false;  /* UiRequest: without it, no Agent UI is offered */
	bool providers = false;  /* ListProviders, OpenProvider: providers it hosts */
};


/* An fd the compositor handed over, named in the environment (which
 * children don't inherit). */
int inherited_fd(const char *var) {
	const char *v = getenv(var);
	if (v == nullptr || *v == '\0')
		return -1;
	char *end = nullptr;
	errno = 0;
	long fd = strtol(v, &end, 10);
	if (errno != 0 || *end != '\0' || fd < 0 || fd > 65535)
		return -1;
	unsetenv(var);
	if (fcntl(static_cast<int>(fd), F_SETFD, FD_CLOEXEC) < 0)
		return -1;
	return static_cast<int>(fd);
}

/* A folder only the user can enter: made so, or refused when it's there
 * and isn't (not a folder, someone else's). */
bool private_dir(const std::string &path) {
	if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
		say("{}: {}", path.c_str(), g_strerror(errno));
		return false;
	}
	struct stat st;
	if (lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
		say("{}: not a folder of this user's", path.c_str());
		return false;
	}
	if ((st.st_mode & 077) != 0 && chmod(path.c_str(), 0700) != 0) {
		say("{}: {}", path.c_str(), g_strerror(errno));
		return false;
	}
	return true;
}

/* $XDG_RUNTIME_DIR/agents/tools/: where the hub's sockets are; "" if it
 * can't be. */
std::string runtime_dir() {
	const char *run = g_getenv("XDG_RUNTIME_DIR");
	if (run == nullptr || *run != '/') {
		say("XDG_RUNTIME_DIR isn't set");
		return {};
	}
	std::string agents = std::string(run) + "/agents";
	if (!private_dir(agents) || !private_dir(agents + "/tools"))
		return {};
	return agents + "/tools";
}

bool get_bool(Hub &hub, const char *name, bool &out) {
	wb::GErrorPtr err;
	wb::GVariantPtr r(g_dbus_connection_call_sync(hub.compositor.get(), nullptr, kPath,
			"org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", kIface, name),
			G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, wb::out_ptr(err)));
	if (!r) {
		say("the compositor's {}: {}", name, err->message);
		return false;
	}
	GVariant *raw = nullptr;
	g_variant_get(r.get(), "(v)", &raw);
	wb::GVariantPtr v(raw);
	bool ok = g_variant_is_of_type(v.get(), G_VARIANT_TYPE_BOOLEAN);
	if (ok)
		out = g_variant_get_boolean(v.get());
	return ok;
}

void on_changed(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer data) {
	auto *hub = static_cast<Hub *>(data);
	const char *iface = nullptr;
	GVariantIter *raw = nullptr;
	g_variant_get(params, "(&sa{sv}as)", &iface, &raw, nullptr);
	wb::GVariantIterPtr changed(raw);
	if (g_strcmp0(iface, kIface) == 0) {
		const char *name;
		GVariant *value;
		while (g_variant_iter_loop(changed.get(), "{&sv}", &name, &value)) {
			if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN))
				continue;
			bool b = g_variant_get_boolean(value);
			if (g_strcmp0(name, "Locked") == 0) {
				hub->locked = b;
				wb::agent::agents_set_locked(b);
				if (!b)
					wb::agent::settings_reload();  /* (a confirmation the lock closed: asked again) */
			}
			else if (g_strcmp0(name, "Away") == 0) {
				hub->away = b;
				wb::agent::calls_set_away(b);
			}
			else if (g_strcmp0(name, "AssistantsStopped") == 0) {
				hub->stopped = b;
				wb::agent::calls_set_stopped(b);
				if (b) {
					wb::agent::settings_stopped();
					wb::agent::ask_hub_stopped();
					wb::agent::hub_state_stopped();
					wb::agent::portal_stopped();
				}
			}
			else
				continue;
			say("changed {}={}", name, b ? "true" : "false");
		}
	}
}

/* Connected, Hello said, the state read and followed. */
bool start(Hub &hub, int fd) {
	wb::GErrorPtr err;
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(fd, wb::out_ptr(err)));
	if (!sock) {
		close(fd);
		say("the compositor's socket: {}", err->message);
		return false;
	}
	wb::GObjectPtr<GSocketConnection> stream(g_socket_connection_factory_create_connection(sock.get()));
	hub.compositor.reset(g_dbus_connection_new_sync(G_IO_STREAM(stream.get()), nullptr,
			G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, wb::out_ptr(err)));
	if (!hub.compositor) {
		say("the compositor's connection: {}", err->message);
		return false;
	}
	g_dbus_connection_set_exit_on_close(hub.compositor.get(), FALSE);
	g_signal_connect(hub.compositor.get(), "closed", G_CALLBACK(+[](GDBusConnection *, gboolean,
			GError *, gpointer data) {
		say("the compositor's connection closed");
		g_main_loop_quit(static_cast<Hub *>(data)->loop);
	}), &hub);
	g_dbus_connection_signal_subscribe(hub.compositor.get(), nullptr, "org.freedesktop.DBus.Properties",
			"PropertiesChanged", kPath, kIface, G_DBUS_SIGNAL_FLAGS_NONE, on_changed, &hub,
			nullptr);

	GVariantBuilder mine;
	g_variant_builder_init(&mine, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&mine, "{sv}", "version", g_variant_new_string(WB_HUB_VERSION));
	g_variant_builder_add(&mine, "{sv}", "agents", g_variant_new_uint32(0));
	wb::GVariantPtr r(g_dbus_connection_call_sync(hub.compositor.get(), nullptr, kPath, kIface, "Hello",
			g_variant_new("(ua{sv})", kVersion, &mine), G_VARIANT_TYPE("(ua{sv})"),
			G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, wb::out_ptr(err)));
	if (!r) {
		say("Hello: {}", err->message);
		return false;
	}
	guint32 version = 0;
	GVariant *raw = nullptr;
	g_variant_get(r.get(), "(u@a{sv})", &version, &raw);
	wb::GVariantPtr info(raw);
	const char *name = "?";
	g_variant_lookup(info.get(), "name", "&s", &name);
	const char *provider = nullptr;
	if (g_variant_lookup(info.get(), "provider", "&s", &provider) && provider != nullptr)
		hub.provider = provider;
	/* (absent is no) */
	gboolean yes = FALSE;
	hub.capture = g_variant_lookup(info.get(), "capture", "b", &yes) && yes;
	yes = FALSE;
	hub.indicator = g_variant_lookup(info.get(), "indicator", "b", &yes) && yes;
	yes = FALSE;
	hub.window_menu = g_variant_lookup(info.get(), "window_menu", "b", &yes) && yes;
	yes = FALSE;
	hub.agent_ui = g_variant_lookup(info.get(), "agent_ui", "b", &yes) && yes;
	yes = FALSE;
	hub.providers = g_variant_lookup(info.get(), "providers", "b", &yes) && yes;
	say("connected to {} (compositor interface {})", name, version);

	if (!get_bool(hub, "Locked", hub.locked) || !get_bool(hub, "Away", hub.away) ||
			!get_bool(hub, "AssistantsStopped", hub.stopped))
		return false;
	say("state locked={} away={} stopped={}", hub.locked ? "true" : "false",
			hub.away ? "true" : "false", hub.stopped ? "true" : "false");
	return true;
}

/* The tunables: suggested values, then the distribution's settings
 * (each system folder, the least preferred first), then the user's. */
wb::agent::Tunables read_tunables() {
	wb::agent::Tunables t;
	std::vector<std::string> notes;
	auto apply = [&](const std::string &dir, bool system) {
		std::string path = dir + "/agents/tools/settings.ini";
		wb::GCharPtr text;
		gsize len = 0;
		if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
			return;
		std::vector<std::string> mine;
		wb::agent::apply_tunables(t, std::string_view(text.get(), len), system, mine);
		for (const std::string &n : mine)
			say("{}: {}", path.c_str(), n.c_str());
	};
	std::vector<std::string> system;
	for (const char *const *d = g_get_system_config_dirs(); *d != nullptr; ++d)
		system.emplace_back(*d);
	for (auto it = system.rbegin(); it != system.rend(); ++it)
		apply(*it, true);
	apply(g_get_user_config_dir(), false);
	return t;
}

}  // namespace

int main() {
	int fd = inherited_fd("AGENT_COMPOSITOR_FD");
	int tools_fd = inherited_fd("AGENT_COMPOSITOR_TOOLS_FD");
	if (fd < 0) {
		say("no compositor interface (AGENT_COMPOSITOR_FD): the compositor starts the hub");
		return 2;
	}
	std::string dir = runtime_dir();
	if (dir.empty())
		return 1;
	Hub hub;
	hub.loop = g_main_loop_new(nullptr, FALSE);
	int status = 0;
	wb::agent::Tunables tunables = read_tunables();
	/* The audit: interrupted calls (a crash's) ended as outcome unknown,
	 * then the hub's start. */
	wb::agent::Audit audit(std::string(g_get_user_state_dir()) + "/agents/tools", tunables);
	if (!audit.ok())
		say("the audit can't be written: {}", audit.error().c_str());
	size_t recovered = audit.recover();
	audit.write(wb::json::Object{{"event", "hub"}, {"what", "started"},
			{"version", WB_HUB_VERSION}, {"recovered", static_cast<double>(recovered)}}, true);
	wb::agent::calls_init(tunables, &audit);
	wb::agent::hub_state_set_propose_rate(tunables.propose_rate);
	wb::agent::agents_set_audit(&audit);
	/* The levels: read now; watched, and raises confirmed, once the
	 * compositor link is up. */
	wb::agent::settings_start(tunables, &audit, false);
	/* Agents bound to profiles: the hub's state; their tokens' files in the
	 * user's config. */
	wb::agent::bindings_load(std::string(g_get_user_state_dir()) + "/agents/tools",
			std::string(g_get_user_config_dir()) + "/agents/tools");
	if (start(hub, fd) && wb::agent::agents_listen(dir + "/agent", WB_HUB_VERSION, tunables)) {
		wb::agent::agents_set_locked(hub.locked);
		wb::agent::calls_set_away(hub.away);
		wb::agent::calls_set_stopped(hub.stopped);  /* (kept through a restart: the compositor's) */
		/* Questions: asked through the compositor, answered back. */
		wb::agent::compositor_link_init(hub.compositor.get());
		wb::agent::compositor_on_answered([](uint32_t id, const std::string &answer,
				const wb::agent::AnswerDetails &d) { wb::agent::calls_answered(id, answer, d); });
		wb::agent::compositor_on_mute([](const std::string &program, int64_t until) {
			wb::agent::hub_state_mute(program, until);
		});
		wb::agent::compositor_on_confirmed([](uint32_t id, bool yes, const std::string &closed) {
			if (wb::agent::portal_confirmed(id, yes, closed))
				return;
			wb::agent::settings_confirmed(id, yes, closed);
			wb::agent::hub_state_confirmed(id, yes && closed.empty());
		});
		/* "Ask AI about this window": the asks offered (with the window
		 * menu), the clicks started; window grants change agents' tools. */
		wb::agent::ask_hub_start(tunables, &audit, hub.window_menu);
		wb::agent::compositor_on_ask_about([](const std::string &window, const std::string &ask,
				const std::string &app_id) { wb::agent::ask_hub_about(window, ask, app_id); });
		wb::agent::calls_on_window_grants([] { wb::agent::agents_tools_changed(); });
		wb::agent::settings_start(tunables, &audit, true);
		/* The state for surfaces, on the session bus (if there's one). */
		wb::agent::hub_state_start(&audit, 100);
		wb::agent::hub_state_load_mutes(std::string(g_get_user_state_dir()) + "/agents/tools/mutes.ini");
		/* The Agent portal (interim): sandboxed agents and providers, on a
		 * bus connection of its own. */
		wb::agent::portal_start(&audit, tunables);
		/* Other programs' providers: those the user approved, started. */
		wb::agent::providers_start_external(std::string(g_get_user_state_dir()) + "/agents/tools",
				WB_HUB_VERSION, tunables);
		wb::agent::providers_listen(dir + "/hub");
		wb::agent::providers_on_approval_lost([](const std::string &id) {
			wb::agent::calls_provider_changed(id);
		});
		wb::agent::providers_on_review([](const std::string &id, bool by_app) {
			wb::agent::hub_state_review_provider(id, by_app);
		});
		/* The providers the compositor hosts (scripts' tools): listed now
		 * and whenever they change, the approved ones opened. */
		if (hub.providers) {
			wb::agent::providers_on_open_hosted([](const std::string &id,
					std::function<void(int, std::string)> done) {
				wb::agent::compositor_open_provider(id, [done](wb::UniqueFd fd, std::string why) {
					done(fd.release(), std::move(why));
				});
			});
			auto list = [] {
				wb::agent::compositor_list_providers(
						[](std::vector<std::pair<std::string, std::string>> hosted) {
					wb::agent::providers_set_hosted(std::move(hosted));
				});
			};
			wb::agent::compositor_on_providers_changed(list);
			list();
		}
		/* The hub's own tools, as far as the compositor supports them. */
		wb::agent::providers_start_desktop(hub.capture, hub.indicator, hub.agent_ui, tunables);
		/* The compositor's own tools, if it offers any. */
		if (tools_fd >= 0 && !hub.provider.empty())
			wb::agent::providers_start_compositor(tools_fd, hub.provider, WB_HUB_VERSION, tunables);
		else if (tools_fd >= 0)
			close(tools_fd);
		g_main_loop_run(hub.loop);
	} else {
		status = 1;
	}
	wb::agent::ask_hub_stop();
	wb::agent::portal_stop();
	wb::agent::hub_state_stop();
	wb::agent::settings_stop();
	wb::agent::agents_stop();
	wb::agent::providers_stop();
	wb::agent::calls_stop();
	wb::agent::compositor_link_stop();
	if (hub.compositor) {
		g_dbus_connection_close_sync(hub.compositor.get(), nullptr, nullptr);
		hub.compositor.reset();
	}
	g_main_loop_unref(hub.loop);
	return status;
}
