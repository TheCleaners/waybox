/*
 * Agent UI's reserved provider (ui_tools.hpp).
 */
#include "waybox/glib_ptr.hpp"
#include "ui_tools.hpp"

#include <gio/gio.h>

#include <algorithm>
#include <format>
#include <map>
#include <memory>

#include "agents.hpp"
#include "file_chooser.hpp"
#include "hub_state.hpp"
#include "say.hpp"
#include "ui_providers.hpp"

namespace wb::agent {

namespace {

constexpr const char *kNotifications = "org.freedesktop.Notifications";
constexpr const char *kNotificationsPath = "/org/freedesktop/Notifications";
constexpr unsigned kMaxActions = 4;
/* A prompt's handle (a UI provider's), apart from a notice's. */
constexpr unsigned kPromptHandle = 1u << 29;
/* A file pick's handle (the portal's). */
constexpr unsigned kPickHandle = 1u << 28;

/* A notice whose buttons wait for the user. */
struct Waiting {
	uint32_t id = 0;
	std::vector<std::string> labels;
	McpClient::Done done;
	McpClient::Progress progress;
	guint keepalive = 0;
	wb::GObjectPtr<GCancellable> cancel{g_cancellable_new()};
};

struct State {
	std::vector<OfferedTool> tools;
	wb::GObjectPtr<GDBusConnection> bus;
	guint action_sub = 0, closed_sub = 0;
	std::map<unsigned, std::unique_ptr<Waiting>> waiting;
	unsigned next = 1;
	guint keepalive_ms = 10000;
};

std::unique_ptr<State> g;

json::Object schema(json::Object properties, json::Array required) {
	return json::Object{{"type", "object"}, {"properties", std::move(properties)},
			{"required", std::move(required)}, {"additionalProperties", false}};
}

json::Object text_prop(const char *description, double max_length) {
	return json::Object{{"type", "string"}, {"description", description}, {"maxLength", max_length}};
}

const json::Object &flow_prop() {
	static const json::Object p = text_prop("Requests of one flow may be shown together (a wizard)", 64);
	return p;
}

OfferedTool tool(const char *name, const char *title, const char *description, json::Object input) {
	OfferedTool t;
	t.provider = std::string(kUiProvider);
	t.provider_name = "Agent UI";
	t.tool = name;
	t.name = std::string(kUiProvider) + "__" + name;
	t.manifest.sensitivity = "ui";
	t.manifest.titles[""] = title;
	t.manifest.description = description;
	/* (what comes back is the user's own answer) */
	t.manifest.untrusted = false;
	t.definition = json::Object{
		{"name", t.name},
		{"title", title},
		{"description", description},
		{"inputSchema", std::move(input)},
		{"annotations", json::Object{{"readOnlyHint", false}, {"destructiveHint", false},
				{"openWorldHint", false}}},
	};
	return t;
}

std::vector<OfferedTool> all_tools() {
	std::vector<OfferedTool> out;
	out.push_back(tool("notify", "Show the user a notice",
			"A notice for the user, with up to four buttons; with buttons, waits for the one "
			"chosen (or none: dismissed). Shown as coming from you, by what you call yourself.",
			schema(json::Object{
				{"title", text_prop("Its heading", 200)},
				{"body", text_prop("Its text (plain)", 2000)},
				{"actions", json::Object{{"type", "array"}, {"maxItems", static_cast<double>(kMaxActions)},
						{"uniqueItems", true}, {"description", "Its buttons' labels"},
						{"items", text_prop("A button's label", 40)}}},
				{"flow", flow_prop()},
			}, json::Array{"title"})));
	out.push_back(tool("ask", "Ask the user a question",
			"A one-line question; the user's answer, or cancelled. A secret one says the answer "
			"goes to you, not the system.",
			schema(json::Object{
				{"prompt", text_prop("The question", 500)},
				{"default", text_prop("Its answer to start from", 500)},
				{"secret", json::Object{{"type", "boolean"}, {"description", "Hide what's typed (a password)"}}},
				{"flow", flow_prop()},
			}, json::Array{"prompt"})));
	out.push_back(tool("choose", "Ask the user to choose",
			"A list to pick from: the item or items chosen, or cancelled.",
			schema(json::Object{
				{"prompt", text_prop("What to choose", 500)},
				{"items", json::Object{{"type", "array"}, {"minItems", 1.0}, {"maxItems", 100.0},
						{"items", text_prop("An item", 200)}}},
				{"multiple", json::Object{{"type", "boolean"}, {"description", "More than one may be chosen"}}},
				{"flow", flow_prop()},
			}, json::Array{"prompt", "items"})));
	out.push_back(tool("form", "Ask the user to fill a form",
			"A form, as MCP elicitation's requestedSchema (a flat object of string, number, "
			"integer, boolean and enum fields): its values, or cancelled.",
			schema(json::Object{
				{"title", text_prop("The form's heading", 200)},
				{"schema", json::Object{{"type", "object"}, {"description", "Its fields (requestedSchema)"}}},
				{"flow", flow_prop()},
			}, json::Array{"title", "schema"})));
	out.push_back(tool("output_open", "Open an output for the user",
			"A place streamed text is shown (a log, a long answer): its id, for output_append.",
			schema(json::Object{{"title", text_prop("Its heading", 200)}, {"flow", flow_prop()}},
					json::Array{"title"})));
	out.push_back(tool("output_append", "Add to an output", "More text for an open output.",
			schema(json::Object{{"id", text_prop("The output's id", 64)},
					{"text", text_prop("The text (plain)", 65536)}}, json::Array{"id", "text"})));
	out.push_back(tool("output_close", "End an output",
			"No more text for it (it stays for the user to read).",
			schema(json::Object{{"id", text_prop("The output's id", 64)}}, json::Array{"id"})));
	out.push_back(tool("progress", "Show progress",
			"Progress on a task: fraction 0 to 1 (or -1: unknown), and what's happening.",
			schema(json::Object{
				{"id", text_prop("An output's or flow's id", 64)},
				{"fraction", json::Object{{"type", "number"}, {"minimum", -1.0}, {"maximum", 1.0}}},
				{"text", text_prop("What's happening", 200)},
			}, json::Array{"id", "text"})));
	out.push_back(tool("pick_file", "Ask the user to pick a file",
			"The desktop's file chooser: the path picked, or cancelled. The pick is the user's "
			"consent to share that file.",
			schema(json::Object{
				{"prompt", text_prop("What the file is for", 200)},
				{"save", json::Object{{"type", "boolean"}, {"description", "A file to save to"}}},
				{"filters", json::Object{{"type", "array"}, {"maxItems", 20.0},
						{"items", text_prop("A pattern (*.png)", 64)}}},
			}, json::Array{"prompt"})));
	return out;
}

json::Object text_result(const std::string &text, json::Object structured) {
	return json::Object{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"structuredContent", std::move(structured)}};
}

void end_waiting(unsigned handle, bool ok, json::Object body) {
	if (!g)
		return;
	auto it = g->waiting.find(handle);
	if (it == g->waiting.end())
		return;
	auto w = std::move(it->second);
	g->waiting.erase(it);
	if (w->keepalive != 0)
		g_source_remove(w->keepalive);
	g_cancellable_cancel(w->cancel.get());
	w->done(ok, body);
}

void close_notification(uint32_t id) {
	if (g && g->bus && id != 0)
		g_dbus_connection_call(g->bus.get(), kNotifications, kNotificationsPath, kNotifications,
				"CloseNotification", g_variant_new("(u)", id), nullptr, G_DBUS_CALL_FLAGS_NONE,
				-1, nullptr, nullptr, nullptr);
}

unsigned waiting_for(uint32_t id) {
	if (g)
		for (const auto &[h, w] : g->waiting)
			if (w->id == id && id != 0)
				return h;
	return 0;
}

void on_action(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer) {
	uint32_t id = 0;
	const char *key = nullptr;
	g_variant_get(params, "(u&s)", &id, &key);
	unsigned h = waiting_for(id);
	if (h == 0)
		return;
	const auto &labels = g->waiting[h]->labels;
	/* (keys a0, a1…: the label at that place) */
	size_t at = 0;
	std::string_view k = key != nullptr ? key : "";
	std::string label;
	if (k.size() > 1 && k[0] == 'a' && std::all_of(k.begin() + 1, k.end(), [](char c) { return c >= '0' && c <= '9'; }))
		at = static_cast<size_t>(std::stoul(std::string(k.substr(1))));
	if (at < labels.size())
		label = labels[at];
	close_notification(id);
	if (label.empty())  /* (the notice itself clicked: its "default" action) */
		end_waiting(h, true, text_result("The user dismissed the notice without choosing.",
				json::Object{{"chosen", nullptr}}));
	else
		end_waiting(h, true, text_result("The user chose: " + label,
				json::Object{{"chosen", label}}));
}

void on_closed(GDBusConnection *, const char *, const char *, const char *, const char *,
		GVariant *params, gpointer) {
	uint32_t id = 0, reason = 0;
	g_variant_get(params, "(uu)", &id, &reason);
	if (unsigned h = waiting_for(id))
		end_waiting(h, true, text_result(reason == 1 ? "The notice expired without a choice."
				: "The user dismissed the notice without choosing.",
				json::Object{{"chosen", nullptr}}));
}

unsigned notify(const json::Object &args, const std::string &from, McpClient::Done done,
		McpClient::Progress progress) {
	auto str = [&](const char *k) {
		auto it = args.find(k);
		return it != args.end() && it->second.string() ? *it->second.string() : std::string();
	};
	std::vector<std::string> labels;
	if (auto a = args.find("actions"); a != args.end() && a->second.array())
		for (const json::Value &v : *a->second.array())
			if (v.string() && labels.size() < kMaxActions)
				labels.push_back(*v.string());
	if (!g->bus) {
		done(false, json::Object{{"code", -32603.0},
				{"message", "no session bus: notices can't be shown"}, {"not_sent", true}});
		return 0;
	}
	UiNotice n = ui_notice(str("title"), str("body"), labels, from);
	GVariantBuilder actions;
	g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
	for (const std::string &s : n.actions)
		g_variant_builder_add(&actions, "s", s.c_str());
	GVariantBuilder hints;
	g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("x-agent-ui"));
	unsigned handle = g->next++;
	auto w = std::make_unique<Waiting>();
	w->labels = labels;
	w->done = std::move(done);
	w->progress = std::move(progress);
	GCancellable *cancel = w->cancel.get();
	g->waiting.emplace(handle, std::move(w));
	/* With buttons: there until the user acts (0); without: the server's
	 * own time (-1). */
	g_dbus_connection_call(g->bus.get(), kNotifications, kNotificationsPath, kNotifications, "Notify",
			g_variant_new("(susssasa{sv}i)", "Assistant", 0u, "dialog-information",
					n.summary.c_str(), n.body.c_str(), &actions, &hints, labels.empty() ? -1 : 0),
			G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, cancel,
			[](GObject *src, GAsyncResult *res, gpointer d) {
		unsigned handle = GPOINTER_TO_UINT(d);
		wb::GErrorPtr err;
		wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
		if (!g || !g->waiting.contains(handle))
			return;  /* (ended meanwhile) */
		if (!r) {
			g_dbus_error_strip_remote_error(err.get());
			end_waiting(handle, false, json::Object{{"code", -32603.0},
					{"message", std::format("the notice couldn't be shown: {}", err->message)}});
			return;
		}
		Waiting &w = *g->waiting[handle];
		g_variant_get(r.get(), "(u)", &w.id);
		if (w.labels.empty()) {
			end_waiting(handle, true, text_result("The notice was shown.",
					json::Object{{"shown", true}}));
			return;
		}
		/* Waiting on the user: said, so the call isn't taken for stuck. */
		w.keepalive = g_timeout_add(g->keepalive_ms, [](gpointer d) -> gboolean {
			unsigned h = GPOINTER_TO_UINT(d);
			if (!g || !g->waiting.contains(h))
				return G_SOURCE_REMOVE;
			if (g->waiting[h]->progress)
				g->waiting[h]->progress(0, json::Value(), "waiting for the user's answer");
			return G_SOURCE_CONTINUE;
		}, GUINT_TO_POINTER(handle));
	}, GUINT_TO_POINTER(handle));
	return handle;
}

}  // namespace

UiNotice ui_notice(const std::string &title, const std::string &body,
		const std::vector<std::string> &labels, const std::string &from) {
	UiNotice n;
	/* Agent UI looks like agent UI: its source said, as a claim. Plain
	 * text (servers may read markup in a body: theirs escaped). */
	auto plain = [](const std::string &s) {
		wb::GCharPtr e(g_markup_escape_text(s.c_str(), -1));
		return std::string(e.get());
	};
	n.summary = title;
	std::string who = from.empty() ? "an assistant" : "an assistant calling itself “" + from + "”";
	n.body = (body.empty() ? std::string() : plain(body) + "\n\n") + "From " + plain(who) + ".";
	for (size_t i = 0; i < labels.size() && i < kMaxActions; ++i) {
		n.actions.push_back(std::format("a{}", i));
		n.actions.push_back(labels[i]);
	}
	return n;
}

void ui_tools_start(const Tunables &t) {
	ui_tools_stop();
	g = std::make_unique<State>();
	g->tools = all_tools();
	g->keepalive_ms = ui_keepalive_ms(t);
	ui_providers_start(t);
	wb::GErrorPtr err;
	g->bus.reset(g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, wb::out_ptr(err)));
	file_chooser_start(g->bus.get(), t);
	if (!g->bus) {
		say("agent UI: no session bus ({}): notices and the file chooser can't be shown", err ? err->message : "?");
		return;
	}
	g->action_sub = g_dbus_connection_signal_subscribe(g->bus.get(), kNotifications, kNotifications,
			"ActionInvoked", kNotificationsPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_action,
			nullptr, nullptr);
	g->closed_sub = g_dbus_connection_signal_subscribe(g->bus.get(), kNotifications, kNotifications,
			"NotificationClosed", kNotificationsPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_closed,
			nullptr, nullptr);
}

void ui_tools_stop() {
	if (!g)
		return;
	file_chooser_stop();
	auto waiting = std::exchange(g->waiting, {});
	for (auto &[h, w] : waiting) {
		if (w->keepalive != 0)
			g_source_remove(w->keepalive);
		g_cancellable_cancel(w->cancel.get());
		close_notification(w->id);
		w->done(false, json::Object{{"code", -32603.0}, {"message", "the hub is ending"}, {"lost", true}});
	}
	if (g->bus) {
		if (g->action_sub != 0)
			g_dbus_connection_signal_unsubscribe(g->bus.get(), g->action_sub);
		if (g->closed_sub != 0)
			g_dbus_connection_signal_unsubscribe(g->bus.get(), g->closed_sub);
	}
	g.reset();
}

const std::vector<OfferedTool> &ui_tools() {
	static const std::vector<OfferedTool> none;
	return g ? g->tools : none;
}

unsigned ui_call(const OfferedTool &t, const json::Object &args, const std::string &from, unsigned conn,
		McpClient::Done done, McpClient::Progress progress) {
	if (!g) {
		done(false, json::Object{{"code", -32603.0}, {"message", "agent UI isn't running"}, {"not_sent", true}});
		return 0;
	}
	auto str = [&](const char *k) {
		auto it = args.find(k);
		return it != args.end() && it->second.string() ? *it->second.string() : std::string();
	};
	auto yes = [&](const char *k) {
		auto it = args.find(k);
		return it != args.end() && it->second.boolean() && *it->second.boolean();
	};
	/* (this agent's windows muted by the user: refused, until when said) */
	if (int64_t until = hub_state_windows_muted(agents_mute_key(conn, nullptr)); until > 0) {
		wb::GCharPtr at(g_date_time_format(wb::GDateTimePtr(g_date_time_new_from_unix_local(until)).get(), "%H:%M"));
		done(false, json::Object{{"code", -32603.0}, {"not_sent", true},
				{"message", std::format("the user muted this assistant's windows until {}", at.get())}});
		return 0;
	}
	/* (a kind the user turned off: refused, the agent told why) */
	std::string kind = t.tool == "output_open" ? "output" : t.tool;
	if (ui_choice().off(kind)) {
		done(false, json::Object{{"code", -32603.0}, {"not_sent", true},
				{"message", std::format("the user turned off {} requests from assistants", kind)}});
		return 0;
	}
	if (t.tool == "notify")
		return notify(args, from, std::move(done), std::move(progress));
	UiPrompt p;
	p.from = from;
	p.flow = str("flow");
	p.conn = conn;
	if (t.tool == "ask") {
		std::string prompt = str("prompt"), def = str("default");
		bool secret = yes("secret");
		p.kind = "ask";
		p.method = "Ask";
		p.secret = secret;
		p.args = [prompt] { return std::vector<GVariant *>{g_variant_new_string(prompt.c_str())}; };
		p.options = [def, secret](GVariantBuilder *b) {
			if (!def.empty())
				g_variant_builder_add(b, "{sv}", "default", g_variant_new_string(def.c_str()));
			if (secret)
				g_variant_builder_add(b, "{sv}", "secret", g_variant_new_boolean(TRUE));
		};
		p.answer = [](GVariant *results) {
			const char *text = "";
			g_variant_lookup(results, "text", "&s", &text);
			return text_result(std::string("The user answered: ") + text, json::Object{{"text", text}});
		};
	} else if (t.tool == "choose") {
		std::vector<std::string> items;
		if (auto a = args.find("items"); a != args.end() && a->second.array())
			for (const json::Value &v : *a->second.array())
				if (v.string())
					items.push_back(*v.string());
		std::string prompt = str("prompt");
		bool multiple = yes("multiple");
		p.kind = "choose";
		p.method = "Choose";
		p.args = [prompt, items] {
			GVariantBuilder b;
			g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
			for (size_t i = 0; i < items.size(); ++i)
				g_variant_builder_add(&b, "(ss)", std::to_string(i).c_str(), items[i].c_str());
			return std::vector<GVariant *>{g_variant_new_string(prompt.c_str()), g_variant_builder_end(&b)};
		};
		p.options = [multiple](GVariantBuilder *b) {
			if (multiple)
				g_variant_builder_add(b, "{sv}", "multiple", g_variant_new_boolean(TRUE));
		};
		p.answer = [items](GVariant *results) {
			json::Array chosen;
			std::string said;
			wb::GVariantPtr ids{g_variant_lookup_value(results, "chosen", G_VARIANT_TYPE("as"))};
			if (ids) {
				GVariantIter it;
				const char *id = nullptr;
				g_variant_iter_init(&it, ids.get());
				while (g_variant_iter_next(&it, "&s", &id)) {
					/* (an id it was given: the item's text; others ignored) */
					char *end = nullptr;
					unsigned long at = std::strtoul(id, &end, 10);
					if (end == id || *end != '\0' || at >= items.size())
						continue;
					chosen.push_back(items[at]);
					said += (said.empty() ? "" : ", ") + items[at];
				}
			}
			if (chosen.empty())
				return text_result("The user chose nothing.", json::Object{{"chosen", std::move(chosen)}});
			return text_result("The user chose: " + said, json::Object{{"chosen", std::move(chosen)}});
		};
	} else if (t.tool == "form") {
		std::string title = str("title");
		std::string schema;
		if (auto s = args.find("schema"); s != args.end())
			schema = json::dump(s->second);
		p.kind = "form";
		p.method = "Form";
		p.secret = true;  /* (a form may hold anything: one prompt only) */
		p.args = [title, schema] {
			return std::vector<GVariant *>{g_variant_new_string(title.c_str()), g_variant_new_string(schema.c_str())};
		};
		p.answer = [](GVariant *results) {
			const char *text = "{}";
			g_variant_lookup(results, "values", "&s", &text);
			auto v = json::parse(text);
			if (!v || v->object() == nullptr)
				return json::Object{{"isError", true}, {"content", json::Array{json::Object{{"type", "text"},
						{"text", "The form's provider answered no values."}}}}};
			return text_result("The user filled the form: " + json::dump(*v), json::Object{{"values", *v}});
		};
	} else if (t.tool == "output_open") {
		ui_output_open(str("title"), from, str("flow"), conn, std::move(done));
		return 0;
	} else if (t.tool == "output_append") {
		ui_output_append(str("id"), str("text"), conn, std::move(done));
		return 0;
	} else if (t.tool == "output_close") {
		ui_output_close(str("id"), conn, std::move(done));
		return 0;
	} else if (t.tool == "progress") {
		double fraction = -1;
		if (auto f = args.find("fraction"); f != args.end() && f->second.number())
			fraction = *f->second.number();
		ui_progress(str("id"), fraction, str("text"), conn, std::move(done));
		return 0;
	} else {  /* pick_file */
		PickFile f{str("prompt"), from, yes("save"), {}};
		if (auto a = args.find("filters"); a != args.end() && a->second.array())
			for (const json::Value &v : *a->second.array())
				if (v.string())
					f.filters.push_back(*v.string());
		unsigned h = pick_file(std::move(f), std::move(done), std::move(progress));
		return h != 0 ? (h | kPickHandle) : 0;
	}
	unsigned h = ui_prompt(std::move(p), std::move(done), std::move(progress));
	return h != 0 ? (h | kPromptHandle) : 0;
}

void ui_agent_left(unsigned conn) {
	ui_providers_agent_left(conn);
}

void ui_cancel(unsigned handle) {
	if (!g)
		return;
	if ((handle & kPromptHandle) != 0)
		return ui_prompt_cancel(handle & ~kPromptHandle);
	if ((handle & kPickHandle) != 0)
		return file_chooser_cancel(handle & ~kPickHandle);
	auto it = g->waiting.find(handle);
	if (it == g->waiting.end())
		return;
	close_notification(it->second->id);
	end_waiting(handle, false, json::Object{{"code", -32800.0}, {"message", "cancelled"}});
}

}  // namespace wb::agent
