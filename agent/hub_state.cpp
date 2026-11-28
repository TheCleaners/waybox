/*
 * The hub's state for surfaces (hub_state.hpp).
 */
#include "hub_state.hpp"

#include <gio/gio.h>

#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "agent_hub_xml.h"
#include "agents.hpp"
#include "audit.hpp"
#include "calls.hpp"
#include "compositor_link.hpp"
#include "providers.hpp"
#include "settings.hpp"

namespace wb::agent {

namespace {

constexpr const char *kName = "org.waybox.AgentHub1";
constexpr const char *kPath = "/org/waybox/AgentHub1";
constexpr const char *kIface = "org.waybox.AgentHub1";
constexpr size_t kProposeRate = 3;  /* a minute (the ProposeRate tunable's suggestion) */

struct State {
	Audit *audit = nullptr;
	size_t recent_max = 100;
	guint owner = 0, registration = 0, idle = 0;
	GDBusConnection *conn = nullptr;
	GDBusNodeInfo *node = nullptr;
	std::map<std::string, GVariant *> last;  /* each property as last sent */
	std::deque<json::Object> recent;          /* CallEnded's, newest last */
	std::deque<gint64> proposed;              /* Propose calls shown (ProposeRate) */
};

State *g = nullptr;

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

/* A property's value now (floating), or nullptr for one unknown. */
GVariant *property(const char *name) {
	std::string n = name;
	if (n == "Version")
		return g_variant_new_uint32(1);
	if (n == "Deprecated")
		return g_variant_new_boolean(FALSE);
	if (n == "Agents")
		return records(agents_state());
	if (n == "Providers")
		return records(providers_state());
	if (n == "Grants")
		return records(calls_grants_state());
	if (n == "Active")
		return records(calls_active_state());
	if (n == "Pending")
		return records(calls_pending_state());
	if (n == "Unconfirmed")
		return records(settings_unconfirmed_state());
	if (n == "Bindings")
		return records(json::Array{});  /* (bindings come with their step) */
	if (n == "Watching")
		return g_variant_new_boolean(FALSE);  /* (capture and input come with theirs) */
	return nullptr;
}

const char *kProperties[] = {"Agents", "Providers", "Grants", "Active", "Pending", "Unconfirmed",
		"Bindings", "Watching"};

gboolean send_changes(gpointer) {
	g->idle = 0;
	if (g->conn == nullptr)
		return G_SOURCE_REMOVE;
	GVariantBuilder changed;
	g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
	bool any = false;
	for (const char *name : kProperties) {
		GVariant *v = g_variant_ref_sink(property(name));
		auto it = g->last.find(name);
		if (it != g->last.end() && g_variant_equal(it->second, v)) {
			g_variant_unref(v);
			continue;
		}
		if (it != g->last.end())
			g_variant_unref(it->second);
		g->last[name] = v;
		g_variant_builder_add(&changed, "{sv}", name, v);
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
		bool found = calls_revoke(id != nullptr ? id : "");
		note("revoke", json::Object{{"grant", std::string(id != nullptr ? id : "")}, {"found", found}});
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
		GVariant *change = nullptr;
		g_variant_get(params, "(@a{sv})", &change);
		const char *k = nullptr;
		std::string kind = g_variant_lookup(change, "kind", "&s", &k) && k != nullptr ? k : "";
		g_variant_unref(change);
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
		if (kind == "level") {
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
	g = new State;
	g->audit = audit;
	g->recent_max = recent_max;
	g->node = g_dbus_node_info_new_for_xml(kAgentHubXml, nullptr);
	g->owner = g_bus_own_name(G_BUS_TYPE_SESSION, kName, G_BUS_NAME_OWNER_FLAGS_NONE,
			[](GDBusConnection *conn, const char *, gpointer) {
				if (g == nullptr)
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

void hub_state_stop() {
	if (g == nullptr)
		return;
	if (g->idle != 0)
		g_source_remove(g->idle);
	if (g->conn != nullptr && g->registration != 0)
		g_dbus_connection_unregister_object(g->conn, g->registration);
	g_bus_unown_name(g->owner);
	g_clear_object(&g->conn);
	for (auto &[k, v] : g->last)
		g_variant_unref(v);
	if (g->node != nullptr)
		g_dbus_node_info_unref(g->node);
	delete g;
	g = nullptr;
}

void hub_state_changed() {
	if (g != nullptr && g->idle == 0)
		g->idle = g_idle_add(send_changes, nullptr);
}

void hub_state_call_started(const json::Object &call) {
	hub_state_changed();
	if (g == nullptr || g->conn == nullptr)
		return;
	g_dbus_connection_emit_signal(g->conn, nullptr, kPath, kIface, "CallStarted",
			g_variant_new("(@a{sv})", record(call)), nullptr);
}

void hub_state_call_ended(const json::Object &call) {
	hub_state_changed();
	if (g == nullptr)
		return;
	g->recent.push_back(call);
	while (g->recent.size() > g->recent_max)
		g->recent.pop_front();
	if (g->conn != nullptr)
		g_dbus_connection_emit_signal(g->conn, nullptr, kPath, kIface, "CallEnded",
				g_variant_new("(@a{sv})", record(call)), nullptr);
}

}  // namespace wb::agent
