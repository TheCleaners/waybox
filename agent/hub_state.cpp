/*
 * The hub's state for surfaces (hub_state.hpp).
 */
#include "hub_state.hpp"

#include <gio/gio.h>

#include <cstdio>
#include <array>
#include <string_view>
#include <unordered_map>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "agent_hub_xml.h"
#include "waybox/numbers.hpp"
#include "agents.hpp"
#include "audit.hpp"
#include "bindings.hpp"
#include "calls.hpp"
#include "compositor_link.hpp"
#include "providers.hpp"
#include "settings.hpp"

namespace wb::agent {

namespace {

constexpr const char *kName = "org.waybox.AgentHub1";
constexpr const char *kPath = "/org/waybox/AgentHub1";
constexpr const char *kIface = "org.waybox.AgentHub1";

/* GVariants held: each unreferenced as it goes. */
struct VariantUnref {
	void operator()(GVariant *v) const { g_variant_unref(v); }
};
using VariantPtr = std::unique_ptr<GVariant, VariantUnref>;
constexpr size_t kProposeRate = 3;  /* a minute (the ProposeRate tunable's suggestion) */

struct State {
	Audit *audit = nullptr;
	size_t recent_max = 100;
	guint owner = 0, registration = 0, idle = 0;
	GDBusConnection *conn = nullptr;
	GDBusNodeInfo *node = nullptr;
	std::unordered_map<std::string, VariantPtr> last;  /* each property as last sent */
	std::deque<json::Object> recent;          /* CallEnded's, newest last */
	std::deque<gint64> proposed;              /* Propose calls shown (ProposeRate) */
	/* Bindings asked to be confirmed: the compositor's id → what was shown. */
	struct Asked {
		std::string profile, label, shown;
		bool remote = false;
	};
	std::unordered_map<uint32_t, Asked> binding_asked;
	~State();
};

std::unique_ptr<State> g;

/* A record as a{sv}: strings s, booleans b, lists of strings as, numbers
 * x (a count, "tools", u). */
GVariant *record(const json::Object &o) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	for (const auto &[k, v] : o) {
		GVariant *val = nullptr;
		if (const std::string *s = v.string())
			val = g_variant_new_string(s->c_str());
		else if (const bool *x = v.boolean())
			val = g_variant_new_boolean(*x);
		else if (const double *n = v.number())
			val = k == "tools" ? g_variant_new_uint32(static_cast<guint32>(*n))
					: g_variant_new_int64(static_cast<gint64>(*n));
		else if (const json::Array *a = v.array()) {
			GVariantBuilder ab;
			g_variant_builder_init(&ab, G_VARIANT_TYPE("as"));
			for (const json::Value &e : *a)
				if (const std::string *s = e.string())
					g_variant_builder_add(&ab, "s", s->c_str());
			val = g_variant_builder_end(&ab);
		}
		if (val != nullptr)
			g_variant_builder_add(&b, "{sv}", k.c_str(), val);
	}
	return g_variant_builder_end(&b);
}

GVariant *records(const json::Array &list) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("aa{sv}"));
	for (const json::Value &v : list)
		if (const json::Object *o = v.object())
			g_variant_builder_add_value(&b, record(*o));
	return g_variant_builder_end(&b);
}

/* Each property's value now (floating), by name; those that change are
 * watched for changes (the first two never do). */
using Getter = GVariant *(*)();
const std::unordered_map<std::string_view, Getter> &properties() {
	static const std::unordered_map<std::string_view, Getter> table{
		{"Version", [] { return g_variant_new_uint32(1); }},
		{"Deprecated", [] { return g_variant_new_boolean(FALSE); }},
		{"Agents", [] { return records(agents_state()); }},
		{"Providers", [] { return records(providers_state()); }},
		{"Grants", [] { return records(calls_grants_state()); }},
		{"Active", [] { return records(calls_active_state()); }},
		{"Pending", [] { return records(calls_pending_state()); }},
		{"Unconfirmed", [] { return records(settings_unconfirmed_state()); }},
		{"Bindings", [] { return records(bindings_state()); }},
		/* (capture and input come with theirs) */
		{"Watching", [] { return g_variant_new_boolean(FALSE); }},
	};
	return table;
}

GVariant *property(std::string_view name) {
	auto it = properties().find(name);
	return it != properties().end() ? it->second() : nullptr;
}

constexpr std::array<std::string_view, 8> kChanging{"Agents", "Providers", "Grants", "Active",
		"Pending", "Unconfirmed", "Bindings", "Watching"};

gboolean send_changes(gpointer) {
	g->idle = 0;
	if (g->conn == nullptr)
		return G_SOURCE_REMOVE;
	GVariantBuilder changed;
	g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
	bool any = false;
	for (std::string_view name : kChanging) {
		VariantPtr v(g_variant_ref_sink(property(name)));
		std::string key(name);
		if (auto it = g->last.find(key); it != g->last.end() && g_variant_equal(it->second.get(), v.get()))
			continue;
		g_variant_builder_add(&changed, "{sv}", key.c_str(), v.get());
		g->last[key] = std::move(v);
		any = true;
	}
	GVariant *body = g_variant_new("(sa{sv}as)", kIface, &changed, nullptr);
	if (any)
		g_dbus_connection_emit_signal(g->conn, nullptr, kPath, "org.freedesktop.DBus.Properties",
				"PropertiesChanged", body, nullptr);
	else
		g_variant_unref(g_variant_ref_sink(body));
	return G_SOURCE_REMOVE;
}

void say(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
void say(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	gchar *text = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	g_printerr("waybox-agent-hub: %s\n", text);
	g_free(text);
}

std::string str(GVariant *dict, const char *key) {
	const char *v = nullptr;
	return g_variant_lookup(dict, key, "&s", &v) && v != nullptr ? v : "";
}

void on_method(GDBusConnection *, const char *sender, const char *, const char *, const char *method,
		GVariant *params, GDBusMethodInvocation *inv, gpointer) {
	auto note = [&](const char *what, json::Object extra = {}) {
		if (g->audit == nullptr)
			return;
		json::Object line{{"event", what}, {"by", "surface"}, {"sender", sender ? sender : ""}};
		for (auto &[k, v] : extra)
			line[k] = std::move(v);
		g->audit->write(std::move(line), true);
	};
	std::string m = method;
	if (m == "RecentCalls") {
		guint32 count = 0;
		g_variant_get(params, "(u)", &count);
		size_t n = std::min<size_t>({count, g->recent_max, g->recent.size()});
		json::Array list;
		for (size_t i = g->recent.size() - n; i < g->recent.size(); ++i)
			list.push_back(g->recent[i]);
		g_dbus_method_invocation_return_value(inv, g_variant_new("(@aa{sv})", records(list)));
		return;
	}
	if (m == "Revoke") {
		const char *id = nullptr;
		g_variant_get(params, "(&s)", &id);
		std::string what = id != nullptr ? id : "";
		/* A binding's id: removed (its token works no more), its connections
		 * closed; else a grant's. */
		bool binding = what.starts_with("b-");
		bool found = binding ? bindings_remove(what) : calls_revoke(what);
		if (binding && found)
			agents_drop_binding(what);
		note("revoke", json::Object{{binding ? "binding" : "grant", what}, {"found", found}});
		hub_state_changed();
		g_dbus_method_invocation_return_value(inv, nullptr);
		return;
	}
	if (m == "RevokeAll") {
		size_t n = calls_revoke_all();
		note("revoke", json::Object{{"all", true}, {"grants", static_cast<double>(n)}});
		hub_state_changed();
		g_dbus_method_invocation_return_value(inv, nullptr);
		return;
	}
	if (m == "Stop") {
		/* (the compositor does what the key does, then says Stopped) */
		note("stop", json::Object{{"what", "asked"}});
		compositor_stop_assistants();
		g_dbus_method_invocation_return_value(inv, nullptr);
		return;
	}
	if (m == "Propose") {
		GVariant *params_change = nullptr;
		g_variant_get(params, "(@a{sv})", &params_change);
		std::string kind = str(params_change, "kind");
		/* (dropped when this call returns) */
		std::unique_ptr<GVariant, decltype(&g_variant_unref)> keep(params_change, g_variant_unref);
		/* ProposeRate: what's past it is refused (each would show the user
		 * a question). */
		gint64 now = g_get_monotonic_time();
		while (!g->proposed.empty() && now - g->proposed.front() > G_USEC_PER_SEC * 60)
			g->proposed.pop_front();
		if (g->proposed.size() >= kProposeRate) {
			note("propose", json::Object{{"kind", kind}, {"refused", "rate"}});
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.LimitsExceeded",
					"too many proposals: at most 3 a minute (ProposeRate)");
			return;
		}
		bool shown = false;
		if (kind == "binding") {
			/* Ahead of time (a profile, a label), or for an agent connected
			 * now ("connection": its id; its program shown, not trusted). */
			std::string profile = str(params_change, "profile"), label = str(params_change, "label");
			std::string conn = str(params_change, "connection");
			if (!bindings_known_profile(profile)) {
				g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
						"a binding's profile: safe, trusted or full");
				return;
			}
			State::Asked asked{profile, label.substr(0, 64),
					conn.empty() ? std::string() : agents_shown(wb::parse_number<unsigned>(conn).value_or(0)), false};
			json::Array lines{std::string("Profile: ") + profile,
					std::string("Label: ") + (asked.label.empty() ? "(none)" : asked.label)};
			if (!asked.shown.empty())
				lines.push_back("Program: " + asked.shown);
			std::string all;
			for (const json::Value &l : lines)
				all += *l.string() + "\n";
			gchar *d = g_compute_checksum_for_string(G_CHECKSUM_SHA256, all.c_str(), -1);
			json::Object change{{"kind", "binding"}, {"lines", lines}, {"profile", profile},
					{"digest", std::string("sha256:") + d}, {"input_pause_ms", 500.0}};
			g_free(d);
			compositor_confirm(change, [asked](uint32_t id) {
				if (g && id != 0)
					g->binding_asked[id] = asked;
			});
			shown = true;
		} else if (kind == "level") {
			shown = settings_propose();
		} else if (kind == "resume") {
			compositor_confirm(json::Object{{"kind", "resume"}}, [](uint32_t) {});
			shown = true;
		} else {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.NotSupported",
					("this version of the hub can't propose \"" + kind + "\"").c_str());
			return;
		}
		g->proposed.push_back(now);
		note("propose", json::Object{{"kind", kind}, {"shown", shown}});
		g_dbus_method_invocation_return_value(inv, nullptr);
		return;
	}
	g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.NotSupported",
			"not supported by this version of the hub");
}

GVariant *on_get(GDBusConnection *, const char *, const char *, const char *, const char *prop,
		GError **error, gpointer) {
	GVariant *v = property(prop);
	if (v == nullptr)
		g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return v;
}

const GDBusInterfaceVTable kVtable = {on_method, on_get, nullptr, {}};

}  // namespace

std::string hub_state_message(const std::string &outcome, const std::string &why) {
	if (outcome == "completed")
		return "It ran.";
	if (outcome == "denied")
		return why == "closed" || why == "timeout" || why == "question-timeout"
				? "The question went unanswered." : "The user said no.";
	if (outcome == "cancelled")
		return "The agent cancelled it before it ran.";
	if (outcome == "cancellation-requested")
		return "The agent cancelled it while it ran.";
	if (outcome == "outcome-unknown")
		return why == "stopped" ? "Stopped while it ran: it may or may not have taken effect."
				: "No answer came in time: it may or may not have taken effect.";
	if (outcome == "refused") {
		if (why == "locked")
			return "The screen was locked.";
		if (why == "stopped")
			return "Assistants are stopped.";
		if (why == "rate" || why == "question-rate")
			return "Too many calls or questions.";
		if (why == "audit")
			return "It couldn't be recorded before it ran.";
		if (why == "away")
			return "The user was away.";
		return "A rule refused it.";
	}
	return "It ended.";
}

void hub_state_start(Audit *audit, size_t recent_max) {
	hub_state_stop();
	g = std::make_unique<State>();
	g->audit = audit;
	g->recent_max = recent_max;
	g->node = g_dbus_node_info_new_for_xml(kAgentHubXml, nullptr);
	g->owner = g_bus_own_name(G_BUS_TYPE_SESSION, kName, G_BUS_NAME_OWNER_FLAGS_NONE,
			[](GDBusConnection *conn, const char *, gpointer) {
				if (!g)
					return;
				GError *err = nullptr;
				g->registration = g_dbus_connection_register_object(conn, kPath,
						g->node->interfaces[0], &kVtable, nullptr, nullptr, &err);
				if (g->registration == 0) {
					say("the state for surfaces isn't published: %s", err->message);
					g_error_free(err);
					return;
				}
				g->conn = G_DBUS_CONNECTION(g_object_ref(conn));
			},
			[](GDBusConnection *, const char *name, gpointer) { say("published as %s", name); },
			[](GDBusConnection *conn, const char *name, gpointer) {
				say(conn == nullptr ? "no session bus: the state for surfaces isn't published"
						: "%s is someone else's: the state for surfaces isn't published", name);
			},
			nullptr, nullptr);
}

/* (what it holds let go, in order: the object, the name, the connection) */
State::~State() {
	if (idle != 0)
		g_source_remove(idle);
	if (conn != nullptr && registration != 0)
		g_dbus_connection_unregister_object(conn, registration);
	if (owner != 0)
		g_bus_unown_name(owner);
	g_clear_object(&conn);
	if (node != nullptr)
		g_dbus_node_info_unref(node);
}

void hub_state_stop() {
	g.reset();
}

void hub_state_confirmed(uint32_t id, bool yes) {
	if (!g)
		return;
	auto it = g->binding_asked.find(id);
	if (it == g->binding_asked.end())
		return;
	State::Asked a = it->second;
	g->binding_asked.erase(it);
	if (!yes) {
		if (g->audit != nullptr)
			g->audit->write(json::Object{{"event", "binding"}, {"what", "refused"},
					{"profile", a.profile}}, true);
		return;
	}
	/* Exactly what was shown: that profile, that label. */
	std::string error;
	auto b = bindings_create(a.profile, a.label, a.shown, a.remote, &error);
	if (!b) {
		say("a binding couldn't be made: %s", error.c_str());
		return;
	}
	say("bound %s: profile %s, token in %s", b->id.c_str(), b->profile.c_str(), b->token_file.c_str());
	if (g->audit != nullptr)
		g->audit->write(json::Object{{"event", "binding"}, {"what", "created"}, {"binding", b->id},
				{"profile", b->profile}, {"label", b->label}}, true);
	hub_state_changed();
}

void hub_state_changed() {
	if (g && g->idle == 0)
		g->idle = g_idle_add(send_changes, nullptr);
}

void hub_state_call_started(const json::Object &call) {
	hub_state_changed();
	if (!g || g->conn == nullptr)
		return;
	g_dbus_connection_emit_signal(g->conn, nullptr, kPath, kIface, "CallStarted",
			g_variant_new("(@a{sv})", record(call)), nullptr);
}

void hub_state_call_ended(const json::Object &call) {
	hub_state_changed();
	if (!g)
		return;
	g->recent.push_back(call);
	while (g->recent.size() > g->recent_max)
		g->recent.pop_front();
	if (g->conn != nullptr)
		g_dbus_connection_emit_signal(g->conn, nullptr, kPath, kIface, "CallEnded",
				g_variant_new("(@a{sv})", record(call)), nullptr);
}

}  // namespace wb::agent
