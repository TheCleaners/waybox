/*
 * The hub's state for surfaces (hub_state.hpp).
 */
#include "say.hpp"
#include "waybox/glib_ptr.hpp"
#include "hub_state.hpp"
#include "portal.hpp"

#include <gio/gio.h>

#include <cstdio>
#include <array>
#include <charconv>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "agent_hub_xml.h"
#include "waybox/agent_clients.hpp"
#include "waybox/numbers.hpp"
#include "waybox/whole_chars.hpp"
#include "agents.hpp"
#include "ask_hub.hpp"
#include "audit.hpp"
#include "bindings.hpp"
#include "calls.hpp"
#include "compositor_link.hpp"
#include "peer.hpp"
#include "provider_store.hpp"
#include "providers.hpp"
#include "settings.hpp"
#include "ui_tools.hpp"

namespace wb::agent {

namespace {

constexpr const char *kName = "org.waybox.AgentHub1";
constexpr const char *kPath = "/org/waybox/AgentHub1";
constexpr const char *kIface = "org.waybox.AgentHub1";

size_t g_propose_rate = 3;  /* a minute (ProposeRate) */

struct State {
	Audit *audit = nullptr;
	/* Programs the user asked not to be asked by again: by their bus
	 * connection (its unique name, the one identity certain for any
	 * caller), until when (unix seconds), the name shown (its executable's,
	 * a claim) and the watch that drops it once the program quits. Their
	 * Propose is refused meanwhile. Not kept: the program is gone by then. */
	struct ProgramMute {
		int64_t until = 0;
		std::string label;
		guint watch = 0;
	};
	std::unordered_map<std::string, ProgramMute> mutes;
	/* (the name shown for a sender that's asked, for its mute) */
	std::unordered_map<std::string, std::string> asker_labels;
	std::string mutes_path;  /* where window mutes are kept, through restarts */
	/* Agents whose windows (agent UI) the user muted: by agents_mute_key,
	 * until when, and the name shown. A binding's kept with the mutes; a
	 * connection's goes with it (hub_state_agent_left). */
	struct WindowMute {
		int64_t until = 0;
		std::string label;
	};
	std::unordered_map<std::string, WindowMute> window_mutes;
	size_t recent_max = 100;
	guint owner = 0, registration = 0, idle = 0;
	wb::GObjectPtr<GDBusConnection> conn;
	GDBusNodeInfo *node = nullptr;
	std::unordered_map<std::string, wb::GVariantPtr> last;  /* each property as last sent */
	std::deque<json::Object> recent;          /* CallEnded's, newest last */
	std::deque<gint64> proposed;              /* Propose calls shown (ProposeRate) */
	/* Bindings asked to be confirmed: the compositor's id → what was shown. */
	struct Asked {
		std::string profile, label, shown, integration;
		bool remote = false;
	};
	std::unordered_map<uint32_t, Asked> binding_asked;
	/* Providers being approved: the id and the manifest's digest shown. */
	struct ProviderAsked {
		std::string id, digest, definitions;
		std::vector<std::string> languages;
	};
	std::unordered_map<uint32_t, ProviderAsked> provider_asked;
	std::unordered_set<std::string> provider_up;  /* ids with a card up */
	~State();
};

std::unique_ptr<State> g;

/* The compositor's confirmation for a provider: its manifest as it is now
 * and, when it's running, its tools' arguments as assistants will read
 * them (approved only for what was shown). One card up at a time each. */
bool confirm_provider(const std::string &id) {
	auto review = providers_review(id);
	if (!review)
		return false;
	if (!g->provider_up.insert(id).second)
		return true;  /* (its card is up already) */
	json::Array lines;
	for (const std::string &l : review->lines)
		lines.push_back(l);
	json::Object change{{"kind", "provider"}, {"lines", lines}, {"digest", review->digest},
			{"input_pause_ms", 500.0}};
	/* (the same as fields, for a compositor that lays them out; "lines"
	 * for one that doesn't) */
	for (const auto &[k, v] : review->details)
		if (k != "state" && k != "builtin")
			change[k == "program" ? "exec" : k] = v;
	if (!review->lines.empty())
		change["note"] = review->lines[0];  /* (what a yes does now) */
	State::ProviderAsked asked{id, review->digest, review->definitions, review->languages};
	compositor_confirm(change, [asked](uint32_t qid) {
		if (!g)
			return;
		if (qid == 0)
			g->provider_up.erase(asked.id);
		else
			g->provider_asked[qid] = asked;
	});
	return true;
}

/* An integration as the confirmation shows it: its description's name
 * (the agent's own words: shown, not trusted) and its app id; the app id
 * alone if nothing describes it. */
std::string integration_shown(const std::string &app_id) {
	for (const wb::AgentClient &c : wb::load_agent_clients())
		if (c.app_id == app_id && c.name != app_id)
			return std::string(wb::whole_chars(c.name, 64)) + " (" + app_id + ")";
	return app_id;
}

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
		{"Mutes", [] {
			json::Array list;
			if (g)
				for (const auto &[key, m] : g->mutes)
					if (m.until > static_cast<int64_t>(time(nullptr)))
						list.push_back(json::Object{{"key", key}, {"program", m.label},
								{"until", static_cast<double>(m.until)}});
			return records(list);
		}},
		{"WindowMutes", [] {
			json::Array list;
			if (g)
				for (const auto &[key, m] : g->window_mutes)
					if (m.until > static_cast<int64_t>(time(nullptr)))
						list.push_back(json::Object{{"key", key}, {"label", m.label},
								{"until", static_cast<double>(m.until)}});
			return records(list);
		}},
		{"Grants", [] { return records(calls_grants_state()); }},
		{"Active", [] { return records(calls_active_state()); }},
		{"Pending", [] { return records(calls_pending_state()); }},
		{"Unconfirmed", [] { return records(settings_unconfirmed_state()); }},
		{"Bindings", [] { return records(bindings_state()); }},
		/* (capture and input come with theirs) */
		{"Watching", [] { return g_variant_new_boolean(FALSE); }},
		{"Stopped", [] { return g_variant_new_boolean(calls_stopped()); }},
	};
	return table;
}

GVariant *property(std::string_view name) {
	auto it = properties().find(name);
	return it != properties().end() ? it->second() : nullptr;
}

constexpr std::array<std::string_view, 11> kChanging{"Agents", "Providers", "Grants", "Active",
		"Pending", "Unconfirmed", "Bindings", "Watching", "Mutes", "WindowMutes", "Stopped"};

gboolean send_changes(gpointer) {
	ask_hub_refresh();  /* (bindings may have come or gone) */
	g->idle = 0;
	if (g->conn == nullptr)
		return G_SOURCE_REMOVE;
	GVariantBuilder changed;
	g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
	bool any = false;
	for (std::string_view name : kChanging) {
		wb::GVariantPtr v(g_variant_ref_sink(property(name)));
		std::string key(name);
		if (auto it = g->last.find(key); it != g->last.end() && g_variant_equal(it->second.get(), v.get()))
			continue;
		g_variant_builder_add(&changed, "{sv}", key.c_str(), v.get());
		g->last[key] = std::move(v);
		any = true;
	}
	GVariant *body = g_variant_new("(sa{sv}as)", kIface, &changed, nullptr);
	if (any)
		g_dbus_connection_emit_signal(g->conn.get(), nullptr, kPath, "org.freedesktop.DBus.Properties",
				"PropertiesChanged", body, nullptr);
	else
		wb::GVariantPtr(g_variant_ref_sink(body));  /* (a floating one: dropped) */
	return G_SOURCE_REMOVE;
}


std::string str(GVariant *dict, const char *key) {
	const char *v = nullptr;
	return g_variant_lookup(dict, key, "&s", &v) && v != nullptr ? v : "";
}

void save_mutes();

/* A program's mute dropped (its watch with it); whether there was one. */
bool drop_mute(const std::string &key) {
	auto it = g->mutes.find(key);
	if (it == g->mutes.end())
		return false;
	if (it->second.watch != 0)
		g_bus_unwatch_name(it->second.watch);
	g->mutes.erase(it);
	return true;
}

/* Until when the user muted this program, by its connection (0: not
 * muted; past mutes forgotten). */
int64_t muted_until(const std::string &key) {
	auto it = g->mutes.find(key);
	if (it == g->mutes.end())
		return 0;
	if (it->second.until <= static_cast<int64_t>(time(nullptr))) {
		drop_mute(key);
		return 0;
	}
	return it->second.until;
}

/* A surface's call, in the audit (who asked, and what). */
void surface_note(const std::string &sender, const char *what, json::Object extra = {}) {
	if (!g || g->audit == nullptr)
		return;
	json::Object line{{"event", what}, {"by", "surface"}, {"sender", sender}};
	for (auto &[k, v] : extra)
		line[k] = std::move(v);
	g->audit->write(std::move(line), true);
}

/* A proposal past the rate check: shown (the compositor's confirmation),
 * counted unless it's the user's own act (RedeemActivation). */
void propose_now(GDBusMethodInvocation *inv, GVariant *params_change, bool counted,
		const std::string &asker, bool by_program) {
	/* (the cards it sends: marked a program's when it is one) */
	compositor_confirm_asked_by(asker, by_program);
	struct Reset {
		~Reset() { compositor_confirm_asked_by({}, false); }
	} reset;
	std::string sender = g_dbus_method_invocation_get_sender(inv) ? g_dbus_method_invocation_get_sender(inv) : "";
	auto note = [&](const char *what, json::Object extra = {}) { surface_note(sender, what, std::move(extra)); };
	std::string kind = str(params_change, "kind");
	bool shown = false;
	if (kind == "binding") {
		/* Ahead of time (a profile, a label), or for an agent connected
		 * now ("connection": its id; its program shown, not trusted). */
		std::string profile = str(params_change, "profile"), label = str(params_change, "label");
		std::string conn = str(params_change, "connection"), integration = str(params_change, "integration");
		auto invalid = [&](const std::string &why) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
					why.c_str());
		};
		if (!bindings_known_profile(profile))
			return invalid("a binding's profile: safe, trusted or full");
		label = std::string(wb::whole_chars(label, 64));
		if (bindings_label_taken(label))
			return invalid("a binding labeled \"" + label + "\" exists: labels name bindings, one each");
		if (!integration.empty() && !bindings_valid_integration(integration))
			return invalid("integration: not an app id");
		State::Asked asked{profile, label,
				conn.empty() ? std::string() : agents_shown(wb::parse_number<unsigned>(conn).value_or(0)),
				integration, false};
		json::Array lines{std::string("Profile: ") + profile,
				std::string("Label: ") + (asked.label.empty() ? "(none)" : asked.label)};
		if (!integration.empty())
			lines.push_back("For: " + integration_shown(integration));
		if (!asked.shown.empty())
			lines.push_back("Program: " + asked.shown);
		std::string all;
		for (const json::Value &l : lines)
			all += *l.string() + "\n";
		wb::GCharPtr d(g_compute_checksum_for_string(G_CHECKSUM_SHA256, all.c_str(), -1));
		json::Object change{{"kind", "binding"}, {"lines", lines}, {"profile", profile},
				{"digest", std::string("sha256:") + d.get()}, {"input_pause_ms", 500.0}};
		compositor_confirm(change, [asked](uint32_t id) {
			if (g && id != 0)
				g->binding_asked[id] = asked;
		});
		shown = true;
	} else if (kind == "provider") {
		std::string id = str(params_change, "id");
		if (!confirm_provider(id)) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
					("no provider " + id + " (no usable manifest of that Id)").c_str());
			return;
		}
		shown = true;
	} else if (kind == "level") {
		if (std::string why = settings_ignored(); !why.empty()) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.AccessDenied",
					("the user's settings are ignored here, so there's nothing to raise: " + why).c_str());
			return;
		}
		shown = settings_propose();
	} else if (kind == "resume") {
		compositor_confirm(json::Object{{"kind", "resume"}}, [](uint32_t) {});
		shown = true;
	} else {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.NotSupported",
				("this version of the hub can't propose \"" + kind + "\"").c_str());
		return;
	}
	if (counted)
		g->proposed.push_back(g_get_monotonic_time());
	note("propose", json::Object{{"kind", kind}, {"shown", shown}, {"counted", counted}});
	g_dbus_method_invocation_return_value(inv, nullptr);
}

void on_method(GDBusConnection *, const char *sender, const char *, const char *, const char *method,
		GVariant *params, GDBusMethodInvocation *inv, gpointer) {
	auto note = [&](const char *what, json::Object extra = {}) {
		surface_note(sender ? sender : "", what, std::move(extra));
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
	if (m == "ProviderDetails") {
		const char *id = nullptr;
		g_variant_get(params, "(&s)", &id);
		auto d = providers_details(id != nullptr ? id : "");
		if (!d) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
					("no provider " + std::string(id != nullptr ? id : "")).c_str());
			return;
		}
		g_dbus_method_invocation_return_value(inv, g_variant_new("(@a{sv})", to_vardict(*d)));
		return;
	}
	if (m == "Unmute") {
		const char *key = nullptr;
		g_variant_get(params, "(&s)", &key);
		bool found = drop_mute(key != nullptr ? key : "");
		note("unmute", json::Object{{"key", key != nullptr ? key : ""}, {"found", found}});
		g_dbus_method_invocation_return_value(inv, nullptr);
		hub_state_changed();
		return;
	}
	if (m == "MuteWindows") {
		const char *agent = nullptr;
		gint64 until = 0;
		g_variant_get(params, "(&sx)", &agent, &until);
		unsigned conn = 0;
		std::string a = agent != nullptr ? agent : "";
		auto [end, ec] = std::from_chars(a.data(), a.data() + a.size(), conn);
		std::string label;
		std::string key = ec == std::errc() && end == a.data() + a.size() ? agents_mute_key(conn, &label) : "";
		int64_t now = time(nullptr);
		if (key.empty() || until <= now) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
					key.empty() ? ("no agent " + a).c_str() : "that time has passed");
			return;
		}
		/* (a week at most, as the other mutes) */
		g->window_mutes[key] = State::WindowMute{std::min<int64_t>(until, now + 7 * 24 * 3600), label};
		save_mutes();
		note("mute_windows", json::Object{{"key", key}, {"until", static_cast<double>(g->window_mutes[key].until)}});
		say("{}'s windows muted by the user, for {} s", key, g->window_mutes[key].until - now);
		g_dbus_method_invocation_return_value(inv, nullptr);
		/* What it has open goes. */
		for (unsigned c : agents_with_mute_key(key)) {
			calls_end_ui(c);
			ui_agent_left(c);  /* (its outputs and progress too) */
		}
		hub_state_changed();
		return;
	}
	if (m == "UnmuteWindows") {
		const char *key = nullptr;
		g_variant_get(params, "(&s)", &key);
		bool found = g->window_mutes.erase(key != nullptr ? key : "") > 0;
		if (found)
			save_mutes();
		note("unmute_windows", json::Object{{"key", key != nullptr ? key : ""}, {"found", found}});
		g_dbus_method_invocation_return_value(inv, nullptr);
		hub_state_changed();
		return;
	}
	if (m == "RefuseProvider") {
		const char *id = nullptr;
		g_variant_get(params, "(&s)", &id);
		std::string unsaved;
		bool found = providers_refuse(id != nullptr ? id : "", &unsaved);
		note("refuse-provider", json::Object{{"provider", id != nullptr ? id : ""}, {"found", found},
				{"saved", unsaved.empty()}});
		if (found && g->audit != nullptr)
			g->audit->write(json::Object{{"event", "provider"}, {"what", "refused"},
					{"provider", id}, {"saved", unsaved.empty()}}, true);
		hub_state_changed();
		if (!unsaved.empty()) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.waybox.AgentHub1.Error.NotSaved",
					wb::printf_string("refused, but not saved (%s): Waybox keeps trying; until then, "
							"restarting it would undo this", unsaved.c_str()).c_str());
			return;
		}
		g_dbus_method_invocation_return_value(inv, nullptr);
		return;
	}
	if (m == "Revoke") {
		const char *id = nullptr;
		g_variant_get(params, "(&s)", &id);
		std::string what = id != nullptr ? id : "";
		/* A binding's id: removed (its token works no more), its connections
		 * closed; else a grant's. */
		bool binding = what.starts_with("b-");
		std::string unsaved;
		bool found = binding ? bindings_remove(what, &unsaved) : calls_revoke(what);
		if (binding && found) {
			portal_binding_revoked(what);  /* (a sandboxed app's: its sessions end) */
			agents_drop_binding(what);
		}
		note("revoke", json::Object{{binding ? "binding" : "grant", what}, {"found", found},
				{"saved", unsaved.empty()}});
		hub_state_changed();
		/* (revoked now; not written: said, for a restart would undo it) */
		if (!unsaved.empty()) {
			say("revoke {}: not written ({}): trying again", what, unsaved);
			g_dbus_method_invocation_return_dbus_error(inv, "org.waybox.AgentHub1.Error.NotSaved",
					wb::printf_string("revoked, but not saved (%s): Waybox keeps trying; until then, "
							"restarting it would undo this", unsaved.c_str()).c_str());
			return;
		}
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
		/* (done when Stopped says so) */
		if (!compositor_stop_assistants()) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.Failed",
					"no compositor to ask now: use Waybox's stop key");
			return;
		}
		g_dbus_method_invocation_return_value(inv, nullptr);
		return;
	}
	if (m == "Propose") {
		GVariant *params_change = nullptr;
		g_variant_get(params, "(@a{sv})", &params_change);
		std::string kind = str(params_change, "kind");
		/* (dropped when this call returns) */
		wb::GVariantPtr keep(params_change);
		/* ProposeRate: what's past it is refused (each would show the user
		 * a question). */
		/* A provider whose card is up, or waiting to be: nothing new asked,
		 * so not counted (a second click on Review…). */
		if (std::string id = str(params_change, "id"); kind == "provider" && g->provider_up.contains(id)) {
			say("propose provider {}: its card is up already", id);
			g_dbus_method_invocation_return_value(inv, nullptr);
			return;
		}
		/* Who asked (its bus connection; its process, for the user's act
		 * and the name shown) and whether it's the user's own act (the
		 * activation token it passes was made from a physical act given
		 * to it: RedeemActivation): the user's is shown, never counted nor
		 * muted; a program's is refused while the user muted it, or past
		 * ProposeRate, and its card may mute it ("don't ask again": that
		 * program, until it quits). */
		struct Ctx {
			GDBusMethodInvocation *inv;
			wb::GVariantPtr change;
			std::string kind;
			std::string program;
		};
		auto *ctx = new Ctx{inv, wb::GVariantPtr(g_variant_ref(params_change)), kind, {}};
		g_dbus_connection_call(g_dbus_method_invocation_get_connection(inv), "org.freedesktop.DBus",
				"/org/freedesktop/DBus", "org.freedesktop.DBus", "GetConnectionUnixProcessID",
				g_variant_new("(s)", sender), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000,
				nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
			wb::GVariantPtr r(g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr));
			guint32 pid = 0;
			if (r)
				g_variant_get(r.get(), "(u)", &pid);
			auto *c0 = static_cast<Ctx *>(d);
			/* (who to mute: its connection; the name shown, its executable's) */
			const char *sender = g_dbus_method_invocation_get_sender(c0->inv);
			c0->program = sender != nullptr ? sender : "";
			if (g && !c0->program.empty()) {
				std::string exe = pid > 0 ? executable_of(static_cast<pid_t>(pid)) : std::string();
				g->asker_labels[c0->program] = exe.empty() ? c0->program : exe.substr(exe.rfind('/') + 1);
			}
			/* ("activation_token": the xdg-activation token of the act that
			 * asked, from the program's own toolkit) */
			std::string token = str(c0->change.get(), "activation_token");
			compositor_redeem_activation(token, pid, [c0](bool users) {
				std::unique_ptr<Ctx> c(c0);
				if (!g)
					return;
				std::string who = g_dbus_method_invocation_get_sender(c->inv) ? g_dbus_method_invocation_get_sender(c->inv) : "";
				if (!users) {
					if (int64_t until = muted_until(c->program); until > 0) {
						say("propose {}: refused, {} muted by the user", c->kind, c->program);
						surface_note(who, "propose", json::Object{{"kind", c->kind}, {"refused", "muted"}});
						wb::GCharPtr at(g_date_time_format(wb::GDateTimePtr(
								g_date_time_new_from_unix_local(until)).get(), "%H:%M"));
						g_dbus_method_invocation_return_dbus_error(c->inv, "org.freedesktop.DBus.Error.AccessDenied",
								std::format("muted by the user until {}: they asked not to be asked again", at.get()).c_str());
						return;
					}
					gint64 now = g_get_monotonic_time();
					while (!g->proposed.empty() && now - g->proposed.front() > G_USEC_PER_SEC * 60)
						g->proposed.pop_front();
					if (g->proposed.size() >= g_propose_rate) {
						say("propose {}: refused, more than {} a minute (ProposeRate)", c->kind, g_propose_rate);
						surface_note(who, "propose", json::Object{{"kind", c->kind}, {"refused", "rate"}});
						g_dbus_method_invocation_return_dbus_error(c->inv, "org.freedesktop.DBus.Error.LimitsExceeded",
								std::format("too many proposals: at most {} a minute (ProposeRate)", g_propose_rate).c_str());
						return;
					}
				} else {
					say("propose {}: the user's own click: shown, not counted", c->kind);
				}
				propose_now(c->inv, c->change.get(), !users, users ? std::string() : c->program, !users);
			});
		}, ctx);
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
		if (why == "busy")
			return "Its provider was busy with other calls for too long.";
		if (why == "approval")
			return "Its provider's approval changed.";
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
				wb::GErrorPtr err;
				g->registration = g_dbus_connection_register_object(conn, kPath,
						g->node->interfaces[0], &kVtable, nullptr, nullptr, wb::out_ptr(err));
				if (g->registration == 0) {
					say("the state for surfaces isn't published: {}", err->message);
					return;
				}
				g->conn.reset(wb::ref(conn));  /* (the bus's, borrowed) */
			},
			[](GDBusConnection *, const char *name, gpointer) { say("published as {}", name); },
			[](GDBusConnection *conn, const char *name, gpointer) {
				if (conn == nullptr)
					say("no session bus: the state for surfaces isn't published");
				else
					say("{} is someone else's: the state for surfaces isn't published", name);
			},
			nullptr, nullptr);
}

/* (what it holds let go, in order: the object, the name, the connection) */
State::~State() {
	if (idle != 0)
		g_source_remove(idle);
	if (conn != nullptr && registration != 0)
		g_dbus_connection_unregister_object(conn.get(), registration);
	if (owner != 0)
		g_bus_unown_name(owner);
	conn.reset();
	if (node != nullptr)
		g_dbus_node_info_unref(node);
}

void hub_state_stop() {
	if (g)
		for (auto &[key, m] : g->mutes)
			if (m.watch != 0)
				g_bus_unwatch_name(m.watch);
	g.reset();
}

void hub_state_confirmed(uint32_t id, bool yes) {
	if (!g)
		return;
	if (auto p = g->provider_asked.find(id); p != g->provider_asked.end()) {
		State::ProviderAsked a = p->second;
		g->provider_asked.erase(p);
		g->provider_up.erase(a.id);
		bool approved = yes && providers_approve(a.id, a.digest, a.definitions, a.languages);
		/* (its tools changed while shown: shown again, as they are now) */
		if (yes && !approved && !a.definitions.empty())
			confirm_provider(a.id);
		json::Object line{{"event", "provider"},
				{"what", approved ? (a.definitions.empty() ? "approved-to-run" : "approved")
						: yes ? "changed-meanwhile" : "not-approved"},
				{"provider", a.id}, {"digest", a.digest}};
		if (!a.definitions.empty())
			line["definitions"] = a.definitions;
		if (g->audit != nullptr)
			g->audit->write(std::move(line), true);
		hub_state_changed();
		return;
	}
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
	auto b = bindings_create(a.profile, a.label, a.shown, a.integration, a.remote, &error);
	if (!b) {
		say("a binding couldn't be made: {}", error);
		return;
	}
	say("bound {}: profile {}, token in {}", b->id, b->profile, b->token_file);
	if (g->audit != nullptr) {
		json::Object line{{"event", "binding"}, {"what", "created"}, {"binding", b->id},
				{"profile", b->profile}, {"label", b->label}};
		if (!b->integration.empty())
			line["integration"] = b->integration;
		g->audit->write(std::move(line), true);
	}
	hub_state_changed();
}

namespace {

/* The window mutes on disk, the expired ones left out (mode 0600: whose
 * windows the user mutes is theirs). */
void save_mutes() {
	if (!g || g->mutes_path.empty())
		return;
	wb::GKeyFilePtr kf(g_key_file_new());
	int n = 0;
	int64_t now = time(nullptr);
	for (const auto &[key, m] : g->window_mutes) {
		if (m.until <= now || key.starts_with("connection:"))
			continue;
		std::string group = "Windows " + std::to_string(++n);
		g_key_file_set_string(kf.get(), group.c_str(), "Key", key.c_str());
		g_key_file_set_string(kf.get(), group.c_str(), "Label", m.label.c_str());
		g_key_file_set_int64(kf.get(), group.c_str(), "Until", m.until);
	}
	gsize len = 0;
	wb::GCharPtr text(g_key_file_to_data(kf.get(), &len, nullptr));
	wb::GCharPtr dir(g_path_get_dirname(g->mutes_path.c_str()));
	g_mkdir_with_parents(dir.get(), 0700);
	if (!g_file_set_contents_full(g->mutes_path.c_str(), text.get(), static_cast<gssize>(len),
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr))
		say("{}: the mutes couldn't be kept", g->mutes_path);
}

}  // namespace

void hub_state_load_mutes(const std::string &path) {
	if (!g)
		return;
	g->mutes_path = path;
	wb::GKeyFilePtr kf(g_key_file_new());
	if (!g_key_file_load_from_file(kf.get(), path.c_str(), G_KEY_FILE_NONE, nullptr))
		return;
	int64_t now = time(nullptr);
	wb::GStrvPtr groups(g_key_file_get_groups(kf.get(), nullptr));
	for (char **gr = groups.get(); gr != nullptr && *gr != nullptr; ++gr) {
		gint64 until = g_key_file_get_int64(kf.get(), *gr, "Until", nullptr);
		if (g_str_has_prefix(*gr, "Windows ")) {
			wb::GCharPtr key(g_key_file_get_string(kf.get(), *gr, "Key", nullptr));
			wb::GCharPtr label(g_key_file_get_string(kf.get(), *gr, "Label", nullptr));
			if (key && until > now)
				g->window_mutes[key.get()] = State::WindowMute{std::min<int64_t>(until, now + 7 * 24 * 3600),
						label ? label.get() : ""};
		}
		/* (older files' [Mute N] Program=: a program by its executable, no
		 * identity: left out) */
	}
}

void hub_state_agent_left(unsigned conn) {
	if (g && g->window_mutes.erase("connection:" + std::to_string(conn)) > 0)
		hub_state_changed();
}

int64_t hub_state_windows_muted(const std::string &key) {
	if (!g || key.empty())
		return 0;
	auto it = g->window_mutes.find(key);
	if (it == g->window_mutes.end() || it->second.until <= static_cast<int64_t>(time(nullptr)))
		return 0;
	return it->second.until;
}

void hub_state_mute(const std::string &key, int64_t until) {
	if (!g || key.empty() || !g->conn)
		return;
	/* (a week at most: "until tomorrow" is the longest the card offers) */
	int64_t now = time(nullptr);
	drop_mute(key);
	State::ProgramMute &m = g->mutes[key];
	m.until = std::min(until, now + 7 * 24 * 3600);
	auto label = g->asker_labels.find(key);
	m.label = label != g->asker_labels.end() ? label->second : key;
	/* (it quits: its mute goes; a name that's gone already: gone at once) */
	m.watch = g_bus_watch_name_on_connection(g->conn.get(), key.c_str(), G_BUS_NAME_WATCHER_FLAGS_NONE,
			nullptr, [](GDBusConnection *, const char *name, gpointer) {
		if (g && drop_mute(name))
			hub_state_changed();
	}, nullptr, nullptr);
	say("{} ({}) muted by the user, for {} s", m.label, key, m.until - now);
	if (g->audit != nullptr)
		g->audit->write(json::Object{{"event", "mute"}, {"key", key}, {"program", m.label},
				{"until", static_cast<double>(m.until)}}, true);
	hub_state_changed();
}

void hub_state_set_propose_rate(size_t per_minute) {
	g_propose_rate = per_minute;
}

void hub_state_stopped() {
	/* (the compositor dropped its cards, unanswered: a provider's card
	 * asked for again is shown anew, not taken to be up) */
	if (g) {
		g->provider_asked.clear();
		g->provider_up.clear();
	}
}

void hub_state_review_provider(const std::string &id, bool by_app) {
	if (!g)
		return;
	compositor_confirm_asked_by({}, by_app);
	confirm_provider(id);
	compositor_confirm_asked_by({}, false);
}

void hub_state_changed() {
	if (g && g->idle == 0)
		g->idle = g_idle_add(send_changes, nullptr);
}

void hub_state_call_started(const json::Object &call) {
	hub_state_changed();
	if (!g || g->conn == nullptr)
		return;
	g_dbus_connection_emit_signal(g->conn.get(), nullptr, kPath, kIface, "CallStarted",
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
		g_dbus_connection_emit_signal(g->conn.get(), nullptr, kPath, kIface, "CallEnded",
				g_variant_new("(@a{sv})", record(call)), nullptr);
}

}  // namespace wb::agent
