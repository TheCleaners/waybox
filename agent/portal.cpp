/*
 * The Agent portal's interim frontend (portal.hpp).
 */
#include "portal.hpp"

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agent_portal_xml.h"
#include "agents.hpp"
#include "audit.hpp"
#include "bindings.hpp"
#include "compositor_link.hpp"
#include "hub_state.hpp"
#include "mcp_agent.hpp"
#include "portal_identity.hpp"
#include "portal_sessions.hpp"
#include "providers.hpp"
#include "say.hpp"
#include "waybox/agent_clients.hpp"
#include "waybox/glib_ptr.hpp"
#include "waybox/unique_fd.hpp"

namespace wb::agent {

namespace {

constexpr const char *kName = "org.waybox.portal.Agent";
constexpr const char *kPath = "/org/freedesktop/portal/desktop";
constexpr const char *kIface = "org.freedesktop.portal.Agent";
constexpr const char *kRequestIface = "org.freedesktop.portal.Request";
constexpr const char *kSessionIface = "org.freedesktop.portal.Session";
constexpr guint32 kVersion = 1;
constexpr size_t kSessionsPerSender = 4;
constexpr int kCallTimeoutMs = 5000;

constexpr const char *kObjectsXml = R"(<node>
  <interface name="org.freedesktop.portal.Request">
    <method name="Close"/>
    <signal name="Response">
      <arg name="response" type="u"/>
      <arg name="results" type="a{sv}"/>
    </signal>
  </interface>
  <interface name="org.freedesktop.portal.Session">
    <method name="Close"/>
    <signal name="Closed">
      <arg name="details" type="a{sv}"/>
    </signal>
    <property name="version" type="u" access="read"/>
  </interface>
</node>)";

/* A Start waiting for the user's answer. */
struct Pending {
	std::string session, sender, request, app_id, profile, binding;
	bool persist = false;
	uint32_t question = 0;  /* the compositor's id, once it gave one */
};

struct Portal {
	Audit *audit = nullptr;
	Tunables t;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
	wb::GObjectPtr<GDBusConnection> conn;
	GDBusNodeInfo *node = nullptr, *objects = nullptr;
	guint registration = 0, owner = 0;
	PortalSessions sessions{kSessionsPerSender};
	std::unordered_map<std::string, guint> session_regs;   /* session path → its object */
	std::unordered_map<std::string, guint> request_regs;   /* request path → its object */
	std::unordered_map<std::string, Pending> pending;      /* request path → its Start */
	std::unordered_map<uint32_t, std::string> by_question;  /* the compositor's id → request path */
	std::unordered_map<std::string, AppIdentity> apps;     /* sender → its app (fixed for its connection) */
	std::unordered_map<std::string, guint> watches;        /* sender → its name's watch */
	~Portal();
};

std::unique_ptr<Portal> g;

void note(json::Object line, bool important = false) {
	if (g && g->audit != nullptr) {
		line["event"] = "portal";
		g->audit->write(std::move(line), important);
	}
}

/* The app's name as its description says (its own words: shown escaped,
 * beside its app id, which is certain). */
std::string app_shown(const std::string &app_id) {
	for (const wb::AgentClient &c : wb::load_agent_clients())
		if (c.app_id == app_id && !c.name.empty() && c.name != app_id)
			return display_name(c.name, 64);
	return {};
}

void unregister(std::unordered_map<std::string, guint> &regs, const std::string &path) {
	auto it = regs.find(path);
	if (it == regs.end())
		return;
	if (g->conn)
		g_dbus_connection_unregister_object(g->conn.get(), it->second);
	regs.erase(it);
}

/* A Start's request answered (its Response, to its sender alone), its
 * object gone. response: 0 yes, 1 the user said no, 2 anything else. */
void respond(const std::string &request, const std::string &sender, guint32 response,
		const json::Object &results = {}) {
	if (!g || !g->conn)
		return;
	g_dbus_connection_emit_signal(g->conn.get(), sender.c_str(), request.c_str(), kRequestIface, "Response",
			g_variant_new("(u@a{sv})", response, to_vardict(results)), nullptr);
	unregister(g->request_regs, request);
}

/* A Start no longer awaiting its answer: its card, if it's up, closed. */
void forget_question(const Pending &p) {
	if (p.question == 0)
		return;  /* (not given an id yet: closed when it is, in start()) */
	g->by_question.erase(p.question);
	compositor_close_question(p.question);
}

/* A session ended (`why`): its socket closed, its Start's question no
 * longer awaited; Closed sent when the hub ended it, not its app. */
void ended(const PortalSession &s, const char *why, bool by_hub) {
	if (s.role == PortalRole::Provider)
		providers_adopted_close(s.conn, why);
	else if (s.conn != 0 && agents_open(s.conn))
		agents_close(s.conn, why);
	unregister(g->session_regs, s.handle);
	std::erase_if(g->pending, [&](auto &kv) {
		if (kv.second.session != s.handle)
			return false;
		forget_question(kv.second);
		unregister(g->request_regs, kv.first);
		return true;
	});
	if (by_hub && g->conn)
		g_dbus_connection_emit_signal(g->conn.get(), s.sender.c_str(), s.handle.c_str(), kSessionIface, "Closed",
				g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)), nullptr);
	say("portal: {}'s session {} ended ({})", s.app_id, s.handle, why);
	note(json::Object{{"what", "session-ended"}, {"app_id", s.app_id}, {"session", s.handle}, {"why", why}});
}

void sender_gone(const std::string &sender) {
	if (!g)
		return;
	for (const PortalSession &s : g->sessions.end_sender(sender))
		ended(s, "its connection to the bus closed", false);
	g->apps.erase(sender);
	if (auto w = g->watches.find(sender); w != g->watches.end()) {
		g_bus_unwatch_name(w->second);
		g->watches.erase(w);
	}
}

/* Refused, said and recorded: a D-Bus error to the caller. */
void refuse(GDBusMethodInvocation *inv, const char *error, const std::string &why, json::Object audit = {}) {
	const char *sender = g_dbus_method_invocation_get_sender(inv);
	say("portal: {} from {} refused: {}", g_dbus_method_invocation_get_method_name(inv),
			sender != nullptr ? sender : "?", why);
	audit["what"] = "refused";
	audit["method"] = g_dbus_method_invocation_get_method_name(inv);
	audit["sender"] = sender != nullptr ? sender : "";
	audit["why"] = why;
	note(std::move(audit), true);
	g_dbus_method_invocation_return_dbus_error(inv, error, why.c_str());
}

/* The sender's app, for certain (the bus's credentials for it, never what
 * it says), then `then`; none and why if it isn't a sandboxed app's. */
void with_app(const std::string &sender, std::function<void(const AppIdentity *, const std::string &)> then) {
	if (auto it = g->apps.find(sender); it != g->apps.end()) {
		then(&it->second, {});
		return;
	}
	auto *cb = new std::function<void(const AppIdentity *, const std::string &)>(std::move(then));
	struct Ctx {
		std::string sender;
		std::unique_ptr<std::function<void(const AppIdentity *, const std::string &)>> then;
	};
	auto *ctx = new Ctx{sender, std::unique_ptr<std::function<void(const AppIdentity *, const std::string &)>>(cb)};
	g_dbus_connection_call_with_unix_fd_list(g->conn.get(), "org.freedesktop.DBus", "/org/freedesktop/DBus",
			"org.freedesktop.DBus", "GetConnectionCredentials", g_variant_new("(s)", sender.c_str()),
			G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, kCallTimeoutMs, nullptr, g->cancel.get(),
			[](GObject *src, GAsyncResult *res, gpointer data) {
		std::unique_ptr<Ctx> c(static_cast<Ctx *>(data));
		GUnixFDList *raw_fds = nullptr;
		wb::GErrorPtr err;
		wb::GVariantPtr r(g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(src), &raw_fds, res,
				wb::out_ptr(err)));
		wb::GObjectPtr<GUnixFDList> fds(raw_fds);
		if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || !g)
			return;
		if (!r) {
			(*c->then)(nullptr, std::string("the bus doesn't say who it is: ") + err->message);
			return;
		}
		GVariant *dict_raw = nullptr;
		g_variant_get(r.get(), "(@a{sv})", &dict_raw);
		wb::GVariantPtr dict(dict_raw);
		BusCreds creds;
		guint32 uid = 0;
		if (g_variant_lookup(dict.get(), "UnixUserID", "u", &uid))
			creds.uid = uid;
		wb::UniqueFd pidfd;
		gint32 handle = -1;
		if (g_variant_lookup(dict.get(), "ProcessFD", "h", &handle) && fds && handle >= 0 &&
				handle < g_unix_fd_list_get_length(fds.get()))
			pidfd.reset(g_unix_fd_list_get(fds.get(), handle, nullptr));
		creds.pidfd = pidfd.get();
		if (wb::GVariantPtr label{g_variant_lookup_value(dict.get(), "LinuxSecurityLabel", G_VARIANT_TYPE_BYTESTRING)}) {
			gsize n = 0;
			const char *bytes = static_cast<const char *>(g_variant_get_fixed_array(label.get(), &n, 1));
			creds.label = std::string(bytes, n);
		}
		std::string why;
		auto app = app_of(creds, getuid(), &why);
		if (!app) {
			(*c->then)(nullptr, why);
			return;
		}
		/* Known for its connection's life: its sessions end with it. */
		auto [it, fresh] = g->apps.emplace(c->sender, *app);
		if (fresh)
			g->watches[c->sender] = g_bus_watch_name_on_connection(g->conn.get(), c->sender.c_str(),
					G_BUS_NAME_WATCHER_FLAGS_NONE, nullptr,
					[](GDBusConnection *, const char *name, gpointer) { sender_gone(name); }, nullptr, nullptr);
		(*c->then)(&it->second, {});
	}, ctx);
}

std::string str_option(GVariant *options, const char *key) {
	const char *v = nullptr;
	return g_variant_lookup(options, key, "&s", &v) && v != nullptr ? std::string(v) : std::string();
}

/* The token a request or session path ends with: the caller's, if it gave
 * a good one, else one of the hub's. */
std::string token_for(GVariant *options, const char *key) {
	static unsigned next = 0;
	std::string t = str_option(options, key);
	return t.empty() ? std::format("wb{}", ++next) : t;
}

void session_method(GDBusConnection *, const char *sender, const char *path, const char *, const char *method,
		GVariant *, GDBusMethodInvocation *inv, gpointer) {
	std::string why;
	if (!g || g_strcmp0(method, "Close") != 0) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "no such method");
		return;
	}
	if (g->sessions.owned(path, sender != nullptr ? sender : "", &why) == nullptr) {
		refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", why, json::Object{{"session", path}});
		return;
	}
	g_dbus_method_invocation_return_value(inv, nullptr);
	if (auto s = g->sessions.end(path))
		ended(*s, "closed by its app", false);
}

GVariant *session_get(GDBusConnection *, const char *, const char *, const char *, const char *prop, GError **error,
		gpointer) {
	if (g_strcmp0(prop, "version") == 0)
		return g_variant_new_uint32(kVersion);
	g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return nullptr;
}

const GDBusInterfaceVTable kSessionVtable = {session_method, session_get, nullptr, {}};

void request_method(GDBusConnection *, const char *sender, const char *path, const char *, const char *method,
		GVariant *, GDBusMethodInvocation *inv, gpointer) {
	auto it = g ? g->pending.find(path) : decltype(g->pending)::iterator{};
	if (!g || g_strcmp0(method, "Close") != 0 || it == g->pending.end()) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "no such request");
		return;
	}
	if (it->second.sender != (sender != nullptr ? sender : "")) {
		refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", "another connection's request",
				json::Object{{"request", path}});
		return;
	}
	/* Withdrawn: no Response; the session can't be started again. */
	Pending p = std::move(it->second);
	g->pending.erase(it);
	forget_question(p);
	if (PortalSession *s = g->sessions.find(p.session))
		PortalSessions::refused(*s);
	g_dbus_method_invocation_return_value(inv, nullptr);
	unregister(g->request_regs, path);
	say("portal: {}'s Start withdrawn", p.app_id);
	note(json::Object{{"what", "start"}, {"app_id", p.app_id}, {"session", p.session}, {"answer", "withdrawn"}});
}

const GDBusInterfaceVTable kRequestVtable = {request_method, nullptr, nullptr, {}};

void create_session(GDBusMethodInvocation *inv, const AppIdentity &app, GVariant *options) {
	std::string sender = g_dbus_method_invocation_get_sender(inv);
	auto request = portal_object_path("request", sender, token_for(options, "handle_token"));
	auto handle = portal_object_path("session", sender, token_for(options, "session_handle_token"));
	if (!request || !handle) {
		refuse(inv, "org.freedesktop.DBus.Error.InvalidArgs",
				"handle_token, session_handle_token: letters, digits and _ (at most 64)");
		return;
	}
	std::string why;
	if (g->sessions.create(*handle, sender, app.app_id, &why) == nullptr) {
		refuse(inv, "org.freedesktop.DBus.Error.LimitsExceeded", why, json::Object{{"app_id", app.app_id}});
		return;
	}
	wb::GErrorPtr err;
	guint reg = g_dbus_connection_register_object(g->conn.get(), handle->c_str(),
			g_dbus_node_info_lookup_interface(g->objects, kSessionIface), &kSessionVtable, nullptr, nullptr,
			wb::out_ptr(err));
	if (reg == 0) {
		g->sessions.end(*handle);
		refuse(inv, "org.freedesktop.DBus.Error.Failed", std::string("the session's object: ") + err->message);
		return;
	}
	g->session_regs[*handle] = reg;
	g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", request->c_str()));
	respond(*request, sender, 0, json::Object{{"session_handle", *handle}});
	say("portal: {} ({}) made session {}", app.app_id,
			app.kind == AppIdentity::Kind::Flatpak ? "Flatpak" : "Snap", *handle);
	note(json::Object{{"what", "session"}, {"app_id", app.app_id}, {"session", *handle}, {"sender", sender}});
}

/* The user's answer, as Start's Response: the profile, and a new restore
 * token when the answer is remembered. */
void start_answered(PortalSession &s, const std::string &request, const std::string &profile,
		const std::string &binding, const std::string &restore_token, const char *how) {
	PortalSessions::started(s, profile, binding);
	/* (a provider uses no tools: it has no profile) */
	const bool agent = s.role == PortalRole::Agent;
	json::Object results;
	if (agent)
		results["profile"] = profile;
	if (!restore_token.empty())
		results["restore_token"] = restore_token;
	respond(request, s.sender, 0, results);
	say("portal: {}'s session started as {} ({}){}{}", s.app_id, portal_role_name(s.role), how,
			agent ? ", profile " + profile : std::string(), binding.empty() ? "" : (", remembered: " + binding).c_str());
	json::Object line{{"what", "start"}, {"app_id", s.app_id}, {"session", s.handle},
			{"role", portal_role_name(s.role)}, {"answer", how}};
	if (agent)
		line["profile"] = profile;
	if (!binding.empty())
		line["binding"] = binding;
	note(std::move(line), true);
}

void start(GDBusMethodInvocation *inv, const AppIdentity &app, GVariant *params) {
	std::string sender = g_dbus_method_invocation_get_sender(inv);
	const char *handle = nullptr, *parent = nullptr;
	GVariant *options_raw = nullptr;
	g_variant_get(params, "(&o&s@a{sv})", &handle, &parent, &options_raw);
	wb::GVariantPtr options(options_raw);
	std::string why;
	PortalSession *s = g->sessions.owned(handle, sender, &why);
	if (s == nullptr) {
		refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", why,
				json::Object{{"app_id", app.app_id}, {"session", handle}});
		return;
	}
	auto role = portal_role(str_option(options.get(), "role"));
	if (!role) {
		refuse(inv, "org.freedesktop.DBus.Error.InvalidArgs", "role: \"agent\" or \"provider\"");
		return;
	}
	if (!g->sessions.begin_start(*s, *role, &why)) {
		refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", why,
				json::Object{{"app_id", app.app_id}, {"session", s->handle}});
		return;
	}
	const bool provider = *role == PortalRole::Provider;
	/* (nothing to ask the user about without a manifest, or one they refused) */
	if (provider)
		if (why = providers_app_refusal(app.app_id); !why.empty()) {
			PortalSessions::refused(*s);
			refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", why,
					json::Object{{"app_id", app.app_id}, {"session", s->handle}, {"role", "provider"}});
			return;
		}
	auto request = portal_object_path("request", sender, token_for(options.get(), "handle_token"));
	if (!request || g->request_regs.contains(*request)) {
		PortalSessions::refused(*s);
		refuse(inv, "org.freedesktop.DBus.Error.InvalidArgs", "handle_token: letters, digits and _, unused");
		return;
	}
	wb::GErrorPtr err;
	guint reg = g_dbus_connection_register_object(g->conn.get(), request->c_str(),
			g_dbus_node_info_lookup_interface(g->objects, kRequestIface), &kRequestVtable, nullptr, nullptr,
			wb::out_ptr(err));
	if (reg == 0) {
		PortalSessions::refused(*s);
		refuse(inv, "org.freedesktop.DBus.Error.Failed", std::string("the request's object: ") + err->message);
		return;
	}
	g->request_regs[*request] = reg;
	g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", request->c_str()));

	const std::string role_name = portal_role_name(*role);
	/* A restore token: the remembered answer, at once, if it's this app's
	 * (and role's) and still there; another app's refused. */
	if (std::string token = str_option(options.get(), "restore_token"); !token.empty()) {
		Binding b;
		std::string next;
		switch (bindings_app_redeem(app.app_id, role_name, token, &b, &next)) {
		case Restore::Redeemed:
			start_answered(*s, *request, b.profile, b.id, next, "remembered");
			return;
		case Restore::OtherApp:
			PortalSessions::refused(*s);
			say("portal: {} presented another app's restore token: refused", app.app_id);
			note(json::Object{{"what", "refused"}, {"method", "Start"}, {"app_id", app.app_id},
					{"sender", sender}, {"why", "another app's restore token"}}, true);
			respond(*request, sender, 2);
			return;
		case Restore::Unknown:
			say("portal: {}'s restore token is no good (used, or revoked): asked", app.app_id);
			break;
		}
	}
	/* One question per app at a time, and at most ProposeRate a minute. */
	bool waiting = std::ranges::any_of(g->pending, [&](auto &kv) { return kv.second.app_id == app.app_id; });
	if (waiting || !g->sessions.may_ask(app.app_id, g_get_monotonic_time(), g->t.propose_rate)) {
		PortalSessions::refused(*s);
		std::string what = waiting ? "a question for this app is up already"
				: std::format("too many questions: at most {} a minute (ProposeRate)", g->t.propose_rate);
		say("portal: {}'s Start refused: {}", app.app_id, what);
		note(json::Object{{"what", "refused"}, {"method", "Start"}, {"app_id", app.app_id}, {"why", what}});
		respond(*request, sender, 2);
		return;
	}

	gboolean persist = FALSE;
	g_variant_lookup(options.get(), "persist", "b", &persist);
	/* The profile it would get: its remembered answer's, else the default
	 * an unbound agent gets (a provider's record holds the least, unused). */
	auto existing = bindings_app(app.app_id, role_name);
	Pending p{s->handle, sender, *request, app.app_id, existing ? existing->profile : provider ? "safe" : agents_default_profile(),
			existing ? existing->id : std::string(), persist != FALSE, 0};
	std::string name = app_shown(app.app_id);
	json::Array lines{std::string("App: ") + (name.empty() ? app.app_id : name + " (" + app.app_id + ")"),
			std::string(app.kind == AppIdentity::Kind::Flatpak ? "Sandbox: Flatpak" : "Sandbox: Snap"),
			std::string(provider ? "Offers tools to your assistants" : "Uses your desktop's tools as an assistant"),
			provider ? std::string("Its tools: offered only once you've approved them") : "Profile: " + p.profile,
			std::string("Remember: ") + (p.persist ? "yes, until revoked in the settings" : "no, this session only")};
	std::string all;
	for (const json::Value &l : lines)
		all += *l.string() + "\n";
	wb::GCharPtr d(g_compute_checksum_for_string(G_CHECKSUM_SHA256, all.c_str(), -1));
	json::Object change{{"kind", "portal"}, {"app_id", app.app_id}, {"app_name", name}, {"role", role_name},
			{"remember", p.persist}, {"lines", lines},
			{"title", provider ? "Let an app offer tools to your assistants?" : "Let an app use your desktop's tools?"},
			{"digest", std::string("sha256:") + d.get()}, {"input_pause_ms", 500.0}};
	std::string req = *request;
	g->pending.emplace(req, std::move(p));
	/* (asked by a program on its own: the card says so; no "don't ask
	 * again" (an app id isn't a program to mute)) */
	compositor_confirm_asked_by({}, true);
	compositor_confirm(change, [req](uint32_t id) {
		if (!g)
			return;
		auto it = g->pending.find(req);
		if (it == g->pending.end()) {  /* (withdrawn, or its session ended, meanwhile) */
			if (id != 0)
				compositor_close_question(id);
			return;
		}
		if (id == 0) {
			Pending gone = std::move(it->second);
			g->pending.erase(it);
			if (PortalSession *s = g->sessions.find(gone.session))
				PortalSessions::refused(*s);
			say("portal: {}'s question couldn't be asked", gone.app_id);
			respond(req, gone.sender, 2);
			return;
		}
		it->second.question = id;
		g->by_question[id] = req;
	});
	compositor_confirm_asked_by({}, false);
	say("portal: {} asks to start as {}: asked", app.app_id, role_name);
}

/* ConnectAgent and RegisterProvider: a socket for the session, of its role
 * only; the hub's end is an agent's connection or a provider's. */
void connect_socket(GDBusMethodInvocation *inv, const AppIdentity &app, GVariant *params, PortalRole role) {
	std::string sender = g_dbus_method_invocation_get_sender(inv);
	const char *handle = nullptr;
	GVariant *options_raw = nullptr;
	g_variant_get(params, "(&o@a{sv})", &handle, &options_raw);
	wb::GVariantPtr options(options_raw);
	const bool provider = role == PortalRole::Provider;
	std::string why;
	PortalSession *s = g->sessions.owned(handle, sender, &why);
	auto denied = [&] {
		refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", why,
				json::Object{{"app_id", app.app_id}, {"session", handle}});
	};
	if (s == nullptr || !PortalSessions::may_connect(*s, role,
			provider ? providers_adopted_open(s->conn) : agents_open(s->conn), &why))
		return denied();
	/* ("manifest", its Id: only its own app id can be) */
	if (std::string id = str_option(options.get(), "manifest"); provider && !id.empty() && id != s->app_id) {
		why = "manifest " + id + ": not its app id, " + s->app_id;
		return denied();
	}
	if (!(g_dbus_connection_get_capabilities(g->conn.get()) & G_DBUS_CAPABILITY_FLAGS_UNIX_FD_PASSING)) {
		refuse(inv, "org.freedesktop.DBus.Error.NotSupported", "the bus can't pass a socket");
		return;
	}
	int pair[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) {
		refuse(inv, "org.freedesktop.DBus.Error.Failed", std::string("no socket: ") + g_strerror(errno));
		return;
	}
	wb::UniqueFd theirs{pair[1]};
	unsigned conn = 0;
	if (provider) {
		conn = providers_adopt(pair[0], s->app_id, [session = s->handle](bool approved) {
			PortalSession *s = g ? g->sessions.find(session) : nullptr;
			return s != nullptr &&
					g->sessions.may_review(*s, approved, g_get_monotonic_time(), g->t.propose_rate);
		}, &why);
		if (conn == 0)
			return denied();
	} else {
		conn = agents_adopt(pair[0], PortalAgent{s->app_id, s->profile, s->binding});
		if (conn == 0) {
			refuse(inv, "org.freedesktop.DBus.Error.LimitsExceeded", "the hub takes no more agents now (MaxAgents)");
			return;
		}
	}
	s->conn = conn;
	wb::GObjectPtr<GUnixFDList> fds(g_unix_fd_list_new());
	if (g_unix_fd_list_append(fds.get(), theirs.get(), nullptr) < 0) {
		constexpr const char *kWhy = "its socket couldn't be passed";
		if (provider)
			providers_adopted_close(conn, kWhy);
		else
			agents_close(conn, kWhy);
		s->conn = 0;
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.Failed", "no socket to pass");
		return;
	}
	g_dbus_method_invocation_return_value_with_unix_fd_list(inv, g_variant_new("(h)", 0), fds.get());
	say("portal: {}'s session {}: {} socket ({} {})", s->app_id, s->handle, provider ? "a provider" : "an agent",
			portal_role_name(role), conn);
	note(json::Object{{"what", "socket"}, {"app_id", s->app_id}, {"session", s->handle},
			{"role", portal_role_name(role)}, {"conn", static_cast<double>(conn)}});
}

void portal_method(GDBusConnection *, const char *sender_c, const char *, const char *, const char *method_c,
		GVariant *params, GDBusMethodInvocation *inv, gpointer) {
	if (!g) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.Failed", "stopping");
		return;
	}
	std::string sender = sender_c != nullptr ? sender_c : "", method = method_c;
	/* Every call: who's calling, from the bus, first. */
	g_object_ref(inv);
	g_variant_ref(params);
	with_app(sender, [inv, params, method](const AppIdentity *app, const std::string &why) {
		wb::GObjectPtr<GDBusMethodInvocation> held(inv);
		wb::GVariantPtr p(params);
		if (app == nullptr) {
			refuse(inv, "org.freedesktop.DBus.Error.AccessDenied", why);
			return;
		}
		if (method == "CreateSession") {
			GVariant *options = nullptr;
			g_variant_get(p.get(), "(@a{sv})", &options);
			wb::GVariantPtr o(options);
			create_session(inv, *app, o.get());
		} else if (method == "Start") {
			start(inv, *app, p.get());
		} else if (method == "ConnectAgent") {
			connect_socket(inv, *app, p.get(), PortalRole::Agent);
		} else if (method == "RegisterProvider") {
			connect_socket(inv, *app, p.get(), PortalRole::Provider);
		} else {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod",
					"no such method");
		}
	});
}

GVariant *portal_get(GDBusConnection *, const char *, const char *, const char *, const char *prop, GError **error,
		gpointer) {
	if (g_strcmp0(prop, "version") == 0)
		return g_variant_new_uint32(kVersion);
	g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return nullptr;
}

const GDBusInterfaceVTable kPortalVtable = {portal_method, portal_get, nullptr, {}};

void connected(GObject *, GAsyncResult *res, gpointer) {
	wb::GErrorPtr err;
	wb::GObjectPtr<GDBusConnection> conn(g_dbus_connection_new_for_address_finish(res, wb::out_ptr(err)));
	if (g_error_matches(err.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED) || !g)
		return;
	if (!conn) {
		say("portal: no session bus ({}): no Agent portal", err->message);
		return;
	}
	g_dbus_connection_set_exit_on_close(conn.get(), FALSE);
	g->registration = g_dbus_connection_register_object(conn.get(), kPath,
			g_dbus_node_info_lookup_interface(g->node, kIface), &kPortalVtable, nullptr, nullptr, wb::out_ptr(err));
	if (g->registration == 0) {
		say("portal: not published: {}", err->message);
		return;
	}
	g->conn = std::move(conn);
	g->owner = g_bus_own_name_on_connection(g->conn.get(), kName, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
			[](GDBusConnection *, const char *name, gpointer) { say("portal: published as {}", name); },
			[](GDBusConnection *, const char *name, gpointer) {
				say("portal: {} is someone else's: no Agent portal", name);
			},
			nullptr, nullptr);
}

Portal::~Portal() {
	g_cancellable_cancel(cancel.get());
	for (auto &[sender, w] : watches)
		g_bus_unwatch_name(w);
	if (conn) {
		for (auto &[path, reg] : session_regs)
			g_dbus_connection_unregister_object(conn.get(), reg);
		for (auto &[path, reg] : request_regs)
			g_dbus_connection_unregister_object(conn.get(), reg);
		if (registration != 0)
			g_dbus_connection_unregister_object(conn.get(), registration);
	}
	if (owner != 0)
		g_bus_unown_name(owner);
	if (conn)
		g_dbus_connection_close_sync(conn.get(), nullptr, nullptr);
	if (node != nullptr)
		g_dbus_node_info_unref(node);
	if (objects != nullptr)
		g_dbus_node_info_unref(objects);
}

}  // namespace

void portal_start(Audit *audit, const Tunables &t) {
	portal_stop();
	wb::GErrorPtr err;
	wb::GCharPtr address(g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, wb::out_ptr(err)));
	if (!address) {
		say("portal: no session bus ({}): no Agent portal", err->message);
		return;
	}
	g = std::make_unique<Portal>();
	g->audit = audit;
	g->t = t;
	g->node = g_dbus_node_info_new_for_xml(kAgentPortalXml, nullptr);
	g->objects = g_dbus_node_info_new_for_xml(kObjectsXml, nullptr);
	/* A connection of its own: never the hub's state's (the shared one). */
	g_dbus_connection_new_for_address(address.get(),
			static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
					G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
			nullptr, g->cancel.get(), connected, nullptr);
}

void portal_stop() {
	g.reset();
}

bool portal_confirmed(uint32_t id, bool yes, const std::string &closed) {
	if (!g)
		return false;
	auto q = g->by_question.find(id);
	if (q == g->by_question.end())
		return false;
	std::string request = q->second;
	g->by_question.erase(q);
	auto it = g->pending.find(request);
	if (it == g->pending.end())
		return true;
	Pending p = std::move(it->second);
	g->pending.erase(it);
	PortalSession *s = g->sessions.find(p.session);
	if (s == nullptr || s->sender != p.sender)
		return true;  /* (its session ended meanwhile: nothing to start) */
	if (!yes) {
		PortalSessions::refused(*s);
		respond(request, p.sender, closed.empty() ? 1 : 2);
		say("portal: {}: the user said no{}", p.app_id, closed.empty() ? "" : (" (" + closed + ")").c_str());
		note(json::Object{{"what", "start"}, {"app_id", p.app_id}, {"session", p.session},
				{"answer", closed.empty() ? "no" : "closed"}}, true);
		return true;
	}
	/* Exactly what was shown: that profile (its remembered answer's,
	 * which must still be there); remembered if that was asked. */
	if (!p.binding.empty() && !bindings_app(p.app_id, portal_role_name(s->role))) {
		PortalSessions::refused(*s);
		respond(request, p.sender, 2);
		say("portal: {}: its remembered answer was revoked while asked: not started", p.app_id);
		return true;
	}
	std::string binding = p.binding, token;
	if (p.persist) {
		std::string error;
		if (auto r = bindings_app_remember(p.app_id, portal_role_name(s->role), p.profile, &error)) {
			binding = r->first.id;
			token = r->second;
			hub_state_changed();
		} else {
			say("portal: {}'s answer couldn't be remembered: {}", p.app_id, error);
		}
	}
	s->answered = true;
	start_answered(*s, request, p.profile, binding, token, "yes");
	return true;
}

void portal_stopped() {
	if (!g)
		return;
	auto pending = std::exchange(g->pending, {});
	g->by_question.clear();
	for (const auto &[request, p] : pending) {
		if (PortalSession *s = g->sessions.find(p.session))
			PortalSessions::refused(*s);
		respond(request, p.sender, 2);
		say("portal: {}'s Start ended: assistants are stopped", p.app_id);
		note(json::Object{{"what", "start"}, {"app_id", p.app_id}, {"session", p.session}, {"answer", "stopped"}}, true);
	}
}

void portal_binding_revoked(const std::string &binding) {
	if (!g)
		return;
	for (const PortalSession &s : g->sessions.end_binding(binding))
		ended(s, "its remembered answer was revoked", true);
}

}  // namespace wb::agent
