/*
 * waybox-agent-ui: Waybox's built-in UI provider (doc/agent-tools.md, "UI
 * providers"). Ask, choose, form, output and progress, each in a small GTK
 * window. The hub starts it when a request needs it, its socket on standard
 * input, and it speaks org.waybox.AgentUI1 there as peer-to-peer D-Bus
 * (doc/dbus/org.waybox.AgentUI1.xml), the hub the server.
 *
 * Everything shown is an assistant's: each window says whom it's from (the
 * hub's claim text), and nothing looks like the compositor's confirmations.
 * The compositor keeps its windows from taking focus and frames them
 * (UiRequest); answers go back as Response on the request's path, as
 * portals do. Requests sharing a flow follow one another in one window.
 * With nothing shown for a while, it ends; the hub starts it again.
 */
#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif
#include <json-glib/json-glib.h>
#include <libintl.h>
#include <locale.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "waybox/glib_ptr.hpp"
#include "agent_ui_xml.h"

#define _(s) gettext(s)

namespace {

constexpr const char *kAppId = "org.waybox.AgentUI";
constexpr const char *kPath = "/org/waybox/AgentUI1";
constexpr const char *kRequestPrefix = "/org/waybox/AgentUI1/request/";
constexpr const char *kRequestXml =
		"<node><interface name='org.freedesktop.portal.Request'>"
		"<method name='Close'/>"
		"<signal name='Response'><arg type='u'/><arg type='a{sv}'/></signal>"
		"</interface></node>";
/* Nothing shown or open this long: it ends (started again when needed). */
constexpr guint kIdleExitS = 300;
/* A finished progress stays this long before its window goes. */
constexpr guint kProgressDoneMs = 1500;
/* Outputs keep at most this much text (the oldest goes first). */
constexpr int kOutputMaxChars = 1 << 20;
/* A list longer than this gets a filter. */
constexpr size_t kFilterFrom = 8;

constexpr const char *kCss =
		".wb-agent-page { padding: 16px 20px 16px 20px; }"
		".wb-agent-from { font-size: 0.9em; font-weight: bold;"
		"  color: mix(@theme_fg_color, #7c3aed, 0.7); }"
		".wb-agent-prompt { font-size: 1.1em; }"
		".wb-agent-heading { font-size: 1.25em; font-weight: bold; }"
		".wb-agent-note { font-size: 0.9em; opacity: 0.75; }"
		".wb-agent-desc { font-size: 0.9em; opacity: 0.7; }"
		".wb-agent-warn { font-size: 0.9em; }"
		".wb-agent-error { font-size: 0.9em; color: @error_color; }"
		".wb-agent-output { font-family: monospace; padding: 6px; }"
		".wb-agent-list row { padding: 2px 6px; }";

enum class Kind { Ask, Choose, Form };

struct Field {
	std::string key, type, title, desc, format;
	bool required = false;
	std::optional<double> minimum, maximum;
	std::optional<gint64> min_len, max_len, min_items, max_items;
	std::vector<std::pair<std::string, std::string>> options;  /* (value, label) */
	bool none_first = false;  /* (an optional choice: its first entry "none") */
	GtkWidget *widget = nullptr, *error = nullptr;
	std::vector<GtkWidget *> checks;
};

struct Prompt {
	Kind kind = Kind::Ask;
	std::string token, path, flow_key, from, text;
	std::vector<std::pair<std::string, std::string>> items;
	std::vector<Field> fields;
	std::string def, schema;
	std::vector<std::string> defs;
	bool secret = false, multiple = false;
	guint reg = 0, timeout = 0;
	/* Its page, while shown. */
	GtkWidget *entry = nullptr, *ok = nullptr, *list = nullptr;
	GtkWidget *focus = nullptr;  /* (where typing goes, once the page is in its window) */
	std::vector<GtkWidget *> checks;
};

struct Flow {
	GtkWindow *win = nullptr;
	std::deque<std::string> queue;  /* (tokens; the front one shown) */
};

struct Output {
	std::string flow;
	GtkWindow *win = nullptr;
	GtkTextBuffer *buf = nullptr;
	GtkWidget *view = nullptr, *scroll = nullptr, *status = nullptr, *spinner = nullptr,
			*bar = nullptr;
	std::string id;
	bool closed = false;
	bool stuck = true;  /* (following the end: unless the user scrolled back) */
};

struct Progress {
	GtkWindow *win = nullptr;
	GtkWidget *bar = nullptr, *label = nullptr;
	guint pulse = 0, done = 0;
};

/* A pick's card: the file chooser attaches to it (its exported handle). */
struct Card {
	GtkWindow *win = nullptr;
	GDBusMethodInvocation *pending = nullptr;  /* (OpenPickCard: answered once exported) */
	std::string handle;
};

struct App {
	GDBusConnection *conn = nullptr;
	GMainLoop *loop = nullptr;
	GDBusInterfaceInfo *request_iface = nullptr;
	std::map<std::string, std::unique_ptr<Prompt>> prompts;  /* (by token) */
	std::map<std::string, Flow> flows;
	std::map<std::string, Output> outputs;
	std::map<std::string, Progress> progress;
	std::map<std::string, Card> cards;
	unsigned next_output = 1, next_card = 1;
	guint idle = 0;
} g;

std::string from_line(const std::string &from) {
	return std::string(_("From")) + " " + (from.empty() ? _("an assistant") : from);
}

GtkWidget *label(const std::string &text, const char *css = nullptr, bool wrap = true) {
	GtkWidget *l = gtk_label_new(text.c_str());
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	if (wrap) {
		gtk_label_set_wrap(GTK_LABEL(l), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_max_width_chars(GTK_LABEL(l), 60);
	}
	if (css != nullptr)
		gtk_widget_add_css_class(l, css);
	return l;
}

GtkWindow *new_window(const char *title, int width, int height) {
	GtkWindow *w = GTK_WINDOW(gtk_window_new());
	gtk_window_set_title(w, title);
	gtk_window_set_default_size(w, width, height);
	gtk_window_set_icon_name(w, "dialog-question");
	return w;
}

/* --- Ending ------------------------------------------------------------- */

void check_idle() {
	bool busy = !g.prompts.empty() || !g.progress.empty() || !g.cards.empty();
	for (const auto &[id, o] : g.outputs)
		busy = busy || o.win != nullptr || !o.closed;
	if (busy) {
		if (g.idle != 0)
			g_source_remove(g.idle);
		g.idle = 0;
	} else if (g.idle == 0) {
		g.idle = g_timeout_add_seconds(kIdleExitS, [](gpointer) -> gboolean {
			g.idle = 0;
			g_main_loop_quit(g.loop);
			return G_SOURCE_REMOVE;
		}, nullptr);
	}
}

/* --- Prompts ------------------------------------------------------------ */

void show_front(const std::string &flow_key);

/* Answer `token` (0 answered, 1 cancelled by the user, 2 closed) and show
 * the flow's next request, if any. Returns whether its window still has a
 * request (else it's closed, unless `keep_window`: GTK is closing it). */
bool finish(const std::string &token, guint32 code, GVariant *results, bool keep_window = false) {
	auto it = g.prompts.find(token);
	if (it == g.prompts.end()) {
		if (results != nullptr)
			g_variant_unref(g_variant_ref_sink(results));
		return false;
	}
	std::unique_ptr<Prompt> p = std::move(it->second);
	g.prompts.erase(it);
	if (results == nullptr)
		results = g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0);
	g_dbus_connection_emit_signal(g.conn, nullptr, p->path.c_str(), "org.freedesktop.portal.Request",
			"Response", g_variant_new("(u@a{sv})", code, results), nullptr);
	if (p->reg != 0)
		g_dbus_connection_unregister_object(g.conn, p->reg);
	if (p->timeout != 0)
		g_source_remove(p->timeout);
	bool more = false;
	if (auto f = g.flows.find(p->flow_key); f != g.flows.end()) {
		Flow &flow = f->second;
		bool was_front = !flow.queue.empty() && flow.queue.front() == token;
		std::erase(flow.queue, token);
		if (flow.queue.empty()) {
			if (flow.win != nullptr && !keep_window)
				gtk_window_destroy(flow.win);
			g.flows.erase(f);
		} else {
			more = true;
			if (was_front)
				show_front(p->flow_key);
		}
	}
	check_idle();
	return more;
}

GVariant *results_with(const char *key, GVariant *value) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", key, value);
	return g_variant_builder_end(&b);
}

/* The buttons under a page: Cancel and the answer (the window's default). */
GtkWidget *buttons(Prompt &p, const char *answer, GtkWindow *win, GCallback on_ok) {
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(row, GTK_ALIGN_END);
	gtk_widget_set_margin_top(row, 6);
	GtkWidget *cancel = gtk_button_new_with_mnemonic(_("_Cancel"));
	g_signal_connect_data(cancel, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
		finish(static_cast<const char *>(d), 1, nullptr);
	}), g_strdup(p.token.c_str()), [](gpointer d, GClosure *) { g_free(d); }, G_CONNECT_DEFAULT);
	gtk_box_append(GTK_BOX(row), cancel);
	p.ok = gtk_button_new_with_mnemonic(answer);
	gtk_widget_add_css_class(p.ok, "suggested-action");
	g_signal_connect_data(p.ok, "clicked", on_ok, g_strdup(p.token.c_str()),
			[](gpointer d, GClosure *) { g_free(d); }, G_CONNECT_DEFAULT);
	gtk_box_append(GTK_BOX(row), p.ok);
	gtk_window_set_default_widget(win, p.ok);
	return row;
}

Prompt *prompt_of(gpointer token) {
	auto it = g.prompts.find(static_cast<const char *>(token));
	return it == g.prompts.end() ? nullptr : it->second.get();
}

/* Ask */

void ask_answer(GtkButton *, gpointer token) {
	Prompt *p = prompt_of(token);
	if (p == nullptr)
		return;
	const char *text = gtk_editable_get_text(GTK_EDITABLE(p->entry));
	finish(p->token, 0, results_with("text", g_variant_new_string(text)));
}

GtkWidget *ask_page(Prompt &p, GtkWindow *win) {
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_box_append(GTK_BOX(box), label(p.text, "wb-agent-prompt"));
	if (p.secret) {
		p.entry = gtk_password_entry_new();
		gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(p.entry), TRUE);
		g_object_set(p.entry, "activates-default", TRUE, nullptr);
	} else {
		p.entry = gtk_entry_new();
		gtk_entry_set_activates_default(GTK_ENTRY(p.entry), TRUE);
	}
	gtk_editable_set_text(GTK_EDITABLE(p.entry), p.def.c_str());
	gtk_box_append(GTK_BOX(box), p.entry);
	if (p.secret) {
		GtkWidget *warn = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *icon = gtk_image_new_from_icon_name("dialog-warning-symbolic");
		gtk_widget_set_valign(icon, GTK_ALIGN_START);
		gtk_box_append(GTK_BOX(warn), icon);
		gtk_box_append(GTK_BOX(warn), label(_("Your answer goes to the assistant, not to your system. "
				"Don't type the password you log in with."), "wb-agent-warn"));
		gtk_box_append(GTK_BOX(box), warn);
	}
	gtk_box_append(GTK_BOX(box), buttons(p, _("_Answer"), win, G_CALLBACK(ask_answer)));
	p.focus = p.entry;
	return box;
}

/* Choose */

void choose_answer(GtkButton *, gpointer token) {
	Prompt *p = prompt_of(token);
	if (p == nullptr)
		return;
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
	for (size_t i = 0; i < p->checks.size(); ++i)
		if (gtk_check_button_get_active(GTK_CHECK_BUTTON(p->checks[i])))
			g_variant_builder_add(&b, "s", p->items[i].first.c_str());
	finish(p->token, 0, results_with("chosen", g_variant_builder_end(&b)));
}

void choose_update(Prompt &p) {
	bool any = std::ranges::any_of(p.checks, [](GtkWidget *c) {
		return gtk_check_button_get_active(GTK_CHECK_BUTTON(c));
	});
	gtk_widget_set_sensitive(p.ok, p.multiple || any);
}

GtkWidget *choose_page(Prompt &p, GtkWindow *win) {
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_box_append(GTK_BOX(box), label(p.text, "wb-agent-prompt"));
	GtkWidget *filter = nullptr;
	if (p.items.size() > kFilterFrom) {
		filter = gtk_search_entry_new();
		gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(filter), _("Filter"));
		gtk_box_append(GTK_BOX(box), filter);
	}
	p.list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(p.list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(p.list, "wb-agent-list");
	gtk_widget_add_css_class(p.list, "boxed-list");
	GtkWidget *group = nullptr;
	for (const auto &[id, text] : p.items) {
		GtkWidget *c = gtk_check_button_new_with_label(text.c_str());
		if (GtkWidget *l = gtk_check_button_get_child(GTK_CHECK_BUTTON(c)); GTK_IS_LABEL(l)) {
			gtk_label_set_wrap(GTK_LABEL(l), TRUE);
			gtk_label_set_xalign(GTK_LABEL(l), 0);
		}
		if (!p.multiple) {
			if (group == nullptr)
				group = c;
			else
				gtk_check_button_set_group(GTK_CHECK_BUTTON(c), GTK_CHECK_BUTTON(group));
		}
		if (std::ranges::find(p.defs, id) != p.defs.end())
			gtk_check_button_set_active(GTK_CHECK_BUTTON(c), TRUE);
		g_signal_connect_data(c, "toggled", G_CALLBACK(+[](GtkCheckButton *, gpointer d) {
			if (Prompt *p = prompt_of(d))
				choose_update(*p);
		}), g_strdup(p.token.c_str()), [](gpointer d, GClosure *) { g_free(d); }, G_CONNECT_DEFAULT);
		g_object_set_data_full(G_OBJECT(c), "wb-text", g_utf8_casefold(text.c_str(), -1), g_free);
		p.checks.push_back(c);
		gtk_list_box_append(GTK_LIST_BOX(p.list), c);
	}
	if (filter != nullptr) {
		gtk_list_box_set_filter_func(GTK_LIST_BOX(p.list), [](GtkListBoxRow *row, gpointer d) -> gboolean {
			const char *needle = gtk_editable_get_text(GTK_EDITABLE(d));
			if (needle == nullptr || *needle == '\0')
				return TRUE;
			wb::GCharPtr n(g_utf8_casefold(needle, -1));
			auto *text = static_cast<const char *>(g_object_get_data(
					G_OBJECT(gtk_list_box_row_get_child(row)), "wb-text"));
			return text != nullptr && strstr(text, n.get()) != nullptr;
		}, filter, nullptr);
		g_signal_connect_swapped(filter, "search-changed", G_CALLBACK(gtk_list_box_invalidate_filter), p.list);
	}
	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 320);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), p.list);
	gtk_box_append(GTK_BOX(box), scroll);
	if (p.multiple)
		gtk_box_append(GTK_BOX(box), label(_("Pick any number of them."), "wb-agent-note"));
	gtk_box_append(GTK_BOX(box), buttons(p, _("C_hoose"), win, G_CALLBACK(choose_answer)));
	choose_update(p);
	p.focus = filter != nullptr ? filter : !p.checks.empty() ? p.checks.front() : nullptr;
	return box;
}

/* Form */

std::string trimmed(const char *s) {
	std::string t = s != nullptr ? s : "";
	auto sp = [](unsigned char c) { return std::isspace(c) != 0; };
	while (!t.empty() && sp(t.back()))
		t.pop_back();
	size_t i = 0;
	while (i < t.size() && sp(t[i]))
		++i;
	return t.substr(i);
}

std::string number_text(double v) {
	if (std::isfinite(v) && v == std::floor(v) && std::fabs(v) < 1e15)
		return std::format("{}", static_cast<long long>(v));
	return std::format("{}", v);
}

std::optional<double> parse_number(const std::string &s, bool integer) {
	if (s.empty())
		return std::nullopt;
	std::string t = s;
	std::ranges::replace(t, ',', '.');  /* (a decimal comma, as typed in many languages) */
	char *end = nullptr;
	double v = g_ascii_strtod(t.c_str(), &end);
	if (end == t.c_str() || *end != '\0' || !std::isfinite(v))
		return std::nullopt;
	if (integer && v != std::floor(v))
		return std::nullopt;
	return v;
}

bool valid_date(const std::string &s) {
	int y = 0, m = 0, d = 0;
	char extra = 0;
	if (s.size() != 10 || std::sscanf(s.c_str(), "%4d-%2d-%2d%c", &y, &m, &d, &extra) != 3)
		return false;
	return g_date_valid_dmy(static_cast<GDateDay>(d), static_cast<GDateMonth>(m), static_cast<GDateYear>(y));
}

std::optional<std::string> date_time(const std::string &s) {
	std::string t = s;
	if (t.size() > 10 && t[10] == ' ')
		t[10] = 'T';
	GTimeZone *local = g_time_zone_new_local();
	GDateTime *dt = g_date_time_new_from_iso8601(t.c_str(), local);
	g_time_zone_unref(local);
	if (dt == nullptr && t.size() == 16) {  /* (no seconds) */
		t += ":00";
		local = g_time_zone_new_local();
		dt = g_date_time_new_from_iso8601(t.c_str(), local);
		g_time_zone_unref(local);
	}
	if (dt == nullptr)
		return std::nullopt;
	wb::GCharPtr out(g_date_time_format_iso8601(dt));
	g_date_time_unref(dt);
	return std::string(out.get());
}

std::optional<gint64> int_member(JsonObject *o, const char *name) {
	if (!json_object_has_member(o, name))
		return std::nullopt;
	JsonNode *n = json_object_get_member(o, name);
	if (!JSON_NODE_HOLDS_VALUE(n))
		return std::nullopt;
	return static_cast<gint64>(json_node_get_double(n));
}

std::optional<double> double_member(JsonObject *o, const char *name) {
	if (!json_object_has_member(o, name))
		return std::nullopt;
	JsonNode *n = json_object_get_member(o, name);
	if (!JSON_NODE_HOLDS_VALUE(n))
		return std::nullopt;
	return json_node_get_double(n);
}

std::string str_member(JsonObject *o, const char *name) {
	if (o == nullptr || !json_object_has_member(o, name))
		return {};
	JsonNode *n = json_object_get_member(o, name);
	if (!JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_STRING)
		return {};
	return json_node_get_string(n);
}

/* A choice's options: enum (with enumNames), or oneOf/anyOf of const and
 * title. */
std::vector<std::pair<std::string, std::string>> options_of(JsonObject *o) {
	std::vector<std::pair<std::string, std::string>> out;
	if (o == nullptr)
		return out;
	if (JsonArray *e = json_object_has_member(o, "enum") ? json_object_get_array_member(o, "enum") : nullptr) {
		JsonArray *names = json_object_has_member(o, "enumNames")
				? json_object_get_array_member(o, "enumNames") : nullptr;
		for (guint i = 0; i < json_array_get_length(e); ++i) {
			JsonNode *n = json_array_get_element(e, i);
			if (!JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_STRING)
				continue;
			std::string v = json_node_get_string(n), shown = v;
			if (names != nullptr && i < json_array_get_length(names)) {
				JsonNode *nn = json_array_get_element(names, i);
				if (JSON_NODE_HOLDS_VALUE(nn) && json_node_get_value_type(nn) == G_TYPE_STRING)
					shown = json_node_get_string(nn);
			}
			out.emplace_back(v, shown);
		}
		return out;
	}
	for (const char *key : {"oneOf", "anyOf"}) {
		if (!json_object_has_member(o, key))
			continue;
		JsonArray *a = json_object_get_array_member(o, key);
		for (guint i = 0; a != nullptr && i < json_array_get_length(a); ++i) {
			JsonObject *one = json_array_get_object_element(a, i);
			std::string v = str_member(one, "const");
			if (v.empty())
				continue;
			std::string t = str_member(one, "title");
			out.emplace_back(v, t.empty() ? v : t);
		}
		return out;
	}
	return out;
}

/* The schema's fields, in its order; an error when it isn't a form. */
std::optional<std::string> parse_form(const std::string &schema, std::vector<Field> &fields) {
	wb::GObjectPtr<JsonParser> parser(json_parser_new());
	if (!json_parser_load_from_data(parser.get(), schema.c_str(), -1, nullptr))
		return "the schema isn't JSON";
	JsonNode *root = json_parser_get_root(parser.get());
	JsonObject *o = root != nullptr && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : nullptr;
	JsonObject *props = o != nullptr && json_object_has_member(o, "properties")
			? json_object_get_object_member(o, "properties") : nullptr;
	if (props == nullptr)
		return "the schema has no properties";
	std::vector<std::string> required;
	if (JsonArray *r = json_object_has_member(o, "required") ? json_object_get_array_member(o, "required") : nullptr)
		for (guint i = 0; i < json_array_get_length(r); ++i)
			if (const char *s = json_array_get_string_element(r, i))
				required.emplace_back(s);
	GList *keys = json_object_get_members(props);  /* (in the schema's order) */
	for (GList *k = keys; k != nullptr; k = k->next) {
		const char *key = static_cast<const char *>(k->data);
		JsonObject *p = json_object_get_object_member(props, key);
		if (p == nullptr) {
			g_list_free(keys);
			return std::format("field {}: not an object", key);
		}
		Field f;
		f.key = key;
		f.type = str_member(p, "type");
		f.title = str_member(p, "title");
		if (f.title.empty())
			f.title = key;
		f.desc = str_member(p, "description");
		f.format = str_member(p, "format");
		f.required = std::ranges::find(required, f.key) != required.end();
		f.minimum = double_member(p, "minimum");
		f.maximum = double_member(p, "maximum");
		f.min_len = int_member(p, "minLength");
		f.max_len = int_member(p, "maxLength");
		f.options = options_of(p);
		if (f.type == "array") {
			JsonObject *items = json_object_has_member(p, "items") ? json_object_get_object_member(p, "items") : nullptr;
			f.options = options_of(items);
			f.min_items = int_member(p, "minItems");
			f.max_items = int_member(p, "maxItems");
			if (f.options.empty()) {
				g_list_free(keys);
				return std::format("field {}: a list without choices", key);
			}
			f.type = "multi";
		} else if (!f.options.empty()) {
			f.type = "enum";
		} else if (f.type != "string" && f.type != "number" && f.type != "integer" && f.type != "boolean") {
			g_list_free(keys);
			return std::format("field {}: type {} isn't one a form has", key, f.type.empty() ? "(none)" : f.type);
		}
		fields.push_back(std::move(f));
	}
	g_list_free(keys);
	if (fields.empty())
		return "the form has no fields";
	return std::nullopt;
}

/* The default (from the schema) a field starts with. */
JsonNode *default_of(const std::string &schema, const std::string &key) {
	wb::GObjectPtr<JsonParser> parser(json_parser_new());
	if (!json_parser_load_from_data(parser.get(), schema.c_str(), -1, nullptr))
		return nullptr;
	JsonObject *o = json_node_get_object(json_parser_get_root(parser.get()));
	JsonObject *props = json_object_get_object_member(o, "properties");
	JsonObject *p = json_object_get_object_member(props, key.c_str());
	if (p == nullptr || !json_object_has_member(p, "default"))
		return nullptr;
	return json_node_copy(json_object_get_member(p, "default"));
}

std::string node_text(JsonNode *n) {
	if (n == nullptr || !JSON_NODE_HOLDS_VALUE(n))
		return {};
	GType t = json_node_get_value_type(n);
	if (t == G_TYPE_STRING)
		return json_node_get_string(n);
	if (t == G_TYPE_BOOLEAN)
		return json_node_get_boolean(n) ? "true" : "false";
	return number_text(json_node_get_double(n));
}

std::string range_text(const Field &f) {
	if (f.minimum && f.maximum)
		return wb::printf_string(_("From %s to %s"), number_text(*f.minimum).c_str(), number_text(*f.maximum).c_str());
	if (f.minimum)
		return wb::printf_string(_("At least %s"), number_text(*f.minimum).c_str());
	if (f.maximum)
		return wb::printf_string(_("At most %s"), number_text(*f.maximum).c_str());
	return {};
}

/* What's wrong with a field's value, if anything; its value (added to
 * `b`) when fine. */
std::string check_field(Field &f, JsonBuilder *b) {
	if (f.type == "boolean") {
		json_builder_set_member_name(b, f.key.c_str());
		json_builder_add_boolean_value(b, gtk_check_button_get_active(GTK_CHECK_BUTTON(f.widget)));
		return {};
	}
	if (f.type == "enum") {
		guint at = gtk_drop_down_get_selected(GTK_DROP_DOWN(f.widget));
		if (f.none_first) {
			if (at == 0 || at == GTK_INVALID_LIST_POSITION)
				return f.required ? _("Required") : "";
			--at;
		}
		if (at >= f.options.size())
			return _("Required");
		json_builder_set_member_name(b, f.key.c_str());
		json_builder_add_string_value(b, f.options[at].first.c_str());
		return {};
	}
	if (f.type == "multi") {
		std::vector<std::string> on;
		for (size_t i = 0; i < f.checks.size(); ++i)
			if (gtk_check_button_get_active(GTK_CHECK_BUTTON(f.checks[i])))
				on.push_back(f.options[i].first);
		auto n = static_cast<gint64>(on.size());
		if (f.required && n == 0)
			return _("Pick at least one");
		if (f.min_items && n < *f.min_items && (n > 0 || f.required))
			return wb::printf_string(ngettext("Pick at least %d", "Pick at least %d",
					static_cast<unsigned long>(*f.min_items)), static_cast<int>(*f.min_items));
		if (f.max_items && n > *f.max_items)
			return wb::printf_string(ngettext("Pick at most %d", "Pick at most %d",
					static_cast<unsigned long>(*f.max_items)), static_cast<int>(*f.max_items));
		if (n == 0 && !f.required)
			return {};
		json_builder_set_member_name(b, f.key.c_str());
		json_builder_begin_array(b);
		for (const std::string &v : on)
			json_builder_add_string_value(b, v.c_str());
		json_builder_end_array(b);
		return {};
	}
	std::string text = trimmed(gtk_editable_get_text(GTK_EDITABLE(f.widget)));
	if (text.empty())
		return f.required ? _("Required") : "";
	if (f.type == "number" || f.type == "integer") {
		auto v = parse_number(text, f.type == "integer");
		if (!v)
			return f.type == "integer" ? _("A whole number") : _("A number");
		if ((f.minimum && *v < *f.minimum) || (f.maximum && *v > *f.maximum))
			return range_text(f);
		json_builder_set_member_name(b, f.key.c_str());
		if (f.type == "integer")
			json_builder_add_int_value(b, static_cast<gint64>(*v));
		else
			json_builder_add_double_value(b, *v);
		return {};
	}
	auto chars = static_cast<gint64>(g_utf8_strlen(text.c_str(), -1));
	if (f.min_len && chars < *f.min_len)
		return wb::printf_string(ngettext("At least %d character", "At least %d characters",
				static_cast<unsigned long>(*f.min_len)), static_cast<int>(*f.min_len));
	if (f.max_len && chars > *f.max_len)
		return wb::printf_string(ngettext("At most %d character", "At most %d characters",
				static_cast<unsigned long>(*f.max_len)), static_cast<int>(*f.max_len));
	if (f.format == "email") {
		size_t at = text.find('@');
		if (at == 0 || at == std::string::npos || at + 1 >= text.size() || text.find(' ') != std::string::npos)
			return _("An email address (name@example.com)");
	} else if (f.format == "uri") {
		wb::GCharPtr scheme(g_uri_parse_scheme(text.c_str()));
		if (!scheme)
			return _("An address with its scheme (https://…)");
	} else if (f.format == "date") {
		if (!valid_date(text))
			return _("A date (YYYY-MM-DD)");
	} else if (f.format == "date-time") {
		auto dt = date_time(text);
		if (!dt)
			return _("A date and time (YYYY-MM-DD HH:MM)");
		text = *dt;
	}
	json_builder_set_member_name(b, f.key.c_str());
	json_builder_add_string_value(b, text.c_str());
	return {};
}

void form_answer(GtkButton *, gpointer token) {
	Prompt *p = prompt_of(token);
	if (p == nullptr)
		return;
	wb::GObjectPtr<JsonBuilder> b(json_builder_new());
	json_builder_begin_object(b.get());
	GtkWidget *first_bad = nullptr;
	for (Field &f : p->fields) {
		std::string why = check_field(f, b.get());
		gtk_label_set_text(GTK_LABEL(f.error), why.c_str());
		gtk_widget_set_visible(f.error, !why.empty());
		if (!why.empty() && first_bad == nullptr)
			first_bad = f.widget != nullptr ? f.widget : f.checks.front();
	}
	json_builder_end_object(b.get());
	if (first_bad != nullptr) {
		gtk_widget_grab_focus(first_bad);
		return;
	}
	JsonNode *root = json_builder_get_root(b.get());
	wb::GCharPtr text(json_to_string(root, FALSE));
	json_node_unref(root);
	finish(p->token, 0, results_with("values", g_variant_new_string(text.get())));
}

GtkWidget *form_page(Prompt &p, GtkWindow *win, const std::string &schema) {
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_box_append(GTK_BOX(box), label(p.text, "wb-agent-heading"));
	GtkWidget *grid = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *first = nullptr;
	for (Field &f : p.fields) {
		GtkWidget *one = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		JsonNode *def = default_of(schema, f.key);
		std::string title = f.title + (f.required || f.type == "boolean" ? "" : std::string(" ") + _("(optional)"));
		if (f.type == "boolean") {
			f.widget = gtk_check_button_new_with_label(title.c_str());
			if (def != nullptr && JSON_NODE_HOLDS_VALUE(def) && json_node_get_value_type(def) == G_TYPE_BOOLEAN)
				gtk_check_button_set_active(GTK_CHECK_BUTTON(f.widget), json_node_get_boolean(def));
			gtk_box_append(GTK_BOX(one), f.widget);
		} else {
			GtkWidget *l = label(title, nullptr);
			gtk_box_append(GTK_BOX(one), l);
			if (f.type == "enum") {
				std::vector<const char *> shown;
				std::string def_text = node_text(def);
				/* (no default: nothing picked yet, rather than the first) */
				f.none_first = def_text.empty();
				std::string none = f.required ? _("Choose one") : _("(none)");
				if (f.none_first)
					shown.push_back(none.c_str());
				guint at = 0;
				for (size_t i = 0; i < f.options.size(); ++i) {
					if (f.options[i].first == def_text)
						at = static_cast<guint>(shown.size());
					shown.push_back(f.options[i].second.c_str());
				}
				shown.push_back(nullptr);
				f.widget = gtk_drop_down_new_from_strings(shown.data());
				gtk_drop_down_set_selected(GTK_DROP_DOWN(f.widget), at);
				gtk_box_append(GTK_BOX(one), f.widget);
			} else if (f.type == "multi") {
				std::vector<std::string> defs;
				if (def != nullptr && JSON_NODE_HOLDS_ARRAY(def))
					for (guint i = 0; i < json_array_get_length(json_node_get_array(def)); ++i)
						if (const char *s = json_array_get_string_element(json_node_get_array(def), i))
							defs.emplace_back(s);
				for (const auto &[v, shown] : f.options) {
					GtkWidget *c = gtk_check_button_new_with_label(shown.c_str());
					gtk_check_button_set_active(GTK_CHECK_BUTTON(c), std::ranges::find(defs, v) != defs.end());
					f.checks.push_back(c);
					gtk_box_append(GTK_BOX(one), c);
				}
			} else {
				f.widget = gtk_entry_new();
				gtk_entry_set_activates_default(GTK_ENTRY(f.widget), TRUE);
				gtk_editable_set_text(GTK_EDITABLE(f.widget), node_text(def).c_str());
				const char *hint = nullptr;
				if (f.type == "integer") {
					gtk_entry_set_input_purpose(GTK_ENTRY(f.widget), GTK_INPUT_PURPOSE_DIGITS);
				} else if (f.type == "number") {
					gtk_entry_set_input_purpose(GTK_ENTRY(f.widget), GTK_INPUT_PURPOSE_NUMBER);
				} else if (f.format == "email") {
					gtk_entry_set_input_purpose(GTK_ENTRY(f.widget), GTK_INPUT_PURPOSE_EMAIL);
					hint = "name@example.com";
				} else if (f.format == "uri") {
					gtk_entry_set_input_purpose(GTK_ENTRY(f.widget), GTK_INPUT_PURPOSE_URL);
					hint = "https://…";
				} else if (f.format == "date") {
					hint = _("YYYY-MM-DD");
				} else if (f.format == "date-time") {
					hint = _("YYYY-MM-DD HH:MM");
				}
				std::string range = range_text(f);
				if (hint == nullptr && !range.empty())
					hint = range.c_str();
				if (hint != nullptr)
					gtk_entry_set_placeholder_text(GTK_ENTRY(f.widget), hint);
				gtk_box_append(GTK_BOX(one), f.widget);
			}
			gtk_label_set_mnemonic_widget(GTK_LABEL(l), f.widget != nullptr ? f.widget : f.checks.front());
		}
		if (def != nullptr)
			json_node_unref(def);
		if (!f.desc.empty())
			gtk_box_append(GTK_BOX(one), label(f.desc, "wb-agent-desc"));
		f.error = label("", "wb-agent-error");
		gtk_widget_set_visible(f.error, FALSE);
		gtk_box_append(GTK_BOX(one), f.error);
		gtk_box_append(GTK_BOX(grid), one);
		if (first == nullptr)
			first = f.widget != nullptr ? f.widget : f.checks.front();
	}
	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 480);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), grid);
	gtk_box_append(GTK_BOX(box), scroll);
	gtk_box_append(GTK_BOX(box), label(_("Everything you enter here goes to the assistant."), "wb-agent-note"));
	gtk_box_append(GTK_BOX(box), buttons(p, _("_Send"), win, G_CALLBACK(form_answer)));
	p.focus = first;
	return box;
}

/* Pages and windows */

void show_front(const std::string &flow_key) {
	auto f = g.flows.find(flow_key);
	if (f == g.flows.end() || f->second.queue.empty())
		return;
	Prompt *p = g.prompts.at(f->second.queue.front()).get();
	const char *title = p->kind == Kind::Ask ? _("Question from an assistant")
			: p->kind == Kind::Choose ? _("Choice from an assistant") : _("Form from an assistant");
	if (f->second.win == nullptr) {
		f->second.win = new_window(title, p->kind == Kind::Form ? 480 : 440, -1);
		gtk_window_set_resizable(f->second.win, TRUE);
		g_object_set_data_full(G_OBJECT(f->second.win), "wb-flow", g_strdup(flow_key.c_str()), g_free);
		g_signal_connect(f->second.win, "close-request", G_CALLBACK(+[](GtkWindow *w, gpointer) -> gboolean {
			std::string key = static_cast<const char *>(g_object_get_data(G_OBJECT(w), "wb-flow"));
			auto f = g.flows.find(key);
			if (f == g.flows.end() || f->second.queue.empty())
				return FALSE;
			/* Closed by the user: this request cancelled; a next one in
			 * the flow shows in it. */
			bool more = finish(f->second.queue.front(), 1, nullptr, true);
			return more ? TRUE : FALSE;
		}), nullptr);
		GtkEventController *keys = gtk_shortcut_controller_new();
		gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(
				gtk_keyval_trigger_new(GDK_KEY_Escape, static_cast<GdkModifierType>(0)),
				gtk_named_action_new("window.close")));
		gtk_widget_add_controller(GTK_WIDGET(f->second.win), keys);
	} else {
		gtk_window_set_title(f->second.win, title);
	}
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(page, "wb-agent-page");
	gtk_box_append(GTK_BOX(page), label(from_line(p->from), "wb-agent-from"));
	GtkWidget *body = p->kind == Kind::Ask ? ask_page(*p, f->second.win)
			: p->kind == Kind::Choose ? choose_page(*p, f->second.win)
			: form_page(*p, f->second.win, p->schema);
	gtk_box_append(GTK_BOX(page), body);
	gtk_window_set_child(f->second.win, page);
	if (p->focus != nullptr)
		gtk_widget_grab_focus(p->focus);
	gtk_window_present(f->second.win);
}

/* --- Outputs and progress ----------------------------------------------- */

void output_status(Output &o) {
	gtk_label_set_text(GTK_LABEL(o.status), o.closed ? _("Finished") : _("Still running…"));
	gtk_spinner_set_spinning(GTK_SPINNER(o.spinner), !o.closed);
	if (o.closed)
		gtk_widget_set_visible(o.bar, FALSE);
	gtk_widget_set_visible(o.spinner, !o.closed);
}

void copy_all(GtkButton *b, gpointer) {
	GtkTextView *v = GTK_TEXT_VIEW(g_object_get_data(G_OBJECT(b), "wb-view"));
	GtkTextBuffer *buf = gtk_text_view_get_buffer(v);
	GtkTextIter start;
	GtkTextIter end;
	gtk_text_buffer_get_bounds(buf, &start, &end);
	wb::GCharPtr text(gtk_text_buffer_get_text(buf, &start, &end, FALSE));
	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(b)), text.get());
}

void open_output_window(const std::string &id, const std::string &title, const std::string &from) {
	Output &o = g.outputs[id];
	o.id = id;
	o.win = new_window(title.empty() ? _("Output from an assistant") : title.c_str(), 640, 440);
	g_object_set_data_full(G_OBJECT(o.win), "wb-output", g_strdup(id.c_str()), g_free);
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(page, "wb-agent-page");
	gtk_box_append(GTK_BOX(page), label(from_line(from), "wb-agent-from"));
	o.buf = gtk_text_buffer_new(nullptr);
	o.view = gtk_text_view_new_with_buffer(o.buf);
	g_object_unref(o.buf);  /* (the view holds it) */
	gtk_text_view_set_editable(GTK_TEXT_VIEW(o.view), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(o.view), FALSE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(o.view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_monospace(GTK_TEXT_VIEW(o.view), TRUE);
	gtk_widget_add_css_class(o.view, "wb-agent-output");
	o.scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(o.scroll), o.view);
	gtk_widget_set_vexpand(o.scroll, TRUE);
	gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(o.scroll), TRUE);
	gtk_box_append(GTK_BOX(page), o.scroll);
	/* Kept at the end as text comes, unless the user scrolled back. */
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(o.scroll));
	g_signal_connect_data(adj, "changed", G_CALLBACK(+[](GtkAdjustment *a, gpointer d) {
		auto it = g.outputs.find(static_cast<const char *>(d));
		if (it != g.outputs.end() && it->second.stuck)
			gtk_adjustment_set_value(a, gtk_adjustment_get_upper(a) - gtk_adjustment_get_page_size(a));
	}), g_strdup(id.c_str()), [](gpointer d, GClosure *) { g_free(d); }, G_CONNECT_DEFAULT);
	g_signal_connect_data(adj, "value-changed", G_CALLBACK(+[](GtkAdjustment *a, gpointer d) {
		auto it = g.outputs.find(static_cast<const char *>(d));
		if (it != g.outputs.end())
			it->second.stuck = gtk_adjustment_get_value(a) + gtk_adjustment_get_page_size(a) >=
					gtk_adjustment_get_upper(a) - 4;
	}), g_strdup(id.c_str()), [](gpointer d, GClosure *) { g_free(d); }, G_CONNECT_DEFAULT);
	o.bar = gtk_progress_bar_new();
	gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(o.bar), TRUE);
	gtk_widget_set_visible(o.bar, FALSE);
	gtk_box_append(GTK_BOX(page), o.bar);
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	o.spinner = gtk_spinner_new();
	gtk_box_append(GTK_BOX(row), o.spinner);
	o.status = label("", "wb-agent-note", false);
	gtk_widget_set_hexpand(o.status, TRUE);
	gtk_box_append(GTK_BOX(row), o.status);
	GtkWidget *copy = gtk_button_new_with_mnemonic(_("C_opy All"));
	g_signal_connect(copy, "clicked", G_CALLBACK(copy_all), nullptr);
	g_object_set_data(G_OBJECT(copy), "wb-view", o.view);
	gtk_box_append(GTK_BOX(row), copy);
	GtkWidget *close = gtk_button_new_with_mnemonic(_("_Close"));
	g_signal_connect_swapped(close, "clicked", G_CALLBACK(gtk_window_close), o.win);
	gtk_box_append(GTK_BOX(row), close);
	gtk_box_append(GTK_BOX(page), row);
	gtk_window_set_child(o.win, page);
	g_signal_connect(o.win, "close-request", G_CALLBACK(+[](GtkWindow *w, gpointer) -> gboolean {
		/* Dismissed: more text for it is taken and dropped. */
		std::string id = static_cast<const char *>(g_object_get_data(G_OBJECT(w), "wb-output"));
		if (auto it = g.outputs.find(id); it != g.outputs.end()) {
			it->second.win = nullptr;
			if (it->second.closed)
				g.outputs.erase(it);
		}
		check_idle();
		return FALSE;
	}), nullptr);
	GtkEventController *keys = gtk_shortcut_controller_new();
	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(
			gtk_keyval_trigger_new(GDK_KEY_Escape, static_cast<GdkModifierType>(0)),
			gtk_named_action_new("window.close")));
	gtk_widget_add_controller(GTK_WIDGET(o.win), keys);
	output_status(o);
	gtk_window_present(o.win);
}

/* --- A pick's card ------------------------------------------------------- */

/* Gone (the hub closed it, or the user did: then the hub's told). */
void card_end(const std::string &id, bool by_user) {
	auto it = g.cards.find(id);
	if (it == g.cards.end())
		return;
	Card c = std::move(it->second);
	g.cards.erase(it);
	if (c.pending != nullptr)
		g_dbus_method_invocation_return_error(c.pending, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "closed");
	else if (by_user)
		g_dbus_connection_emit_signal(g.conn, nullptr, kPath, "org.waybox.AgentUI1", "PickCardClosed",
				g_variant_new("(s)", id.c_str()), nullptr);
#ifdef GDK_WINDOWING_WAYLAND
	GdkSurface *s = c.win != nullptr ? gtk_native_get_surface(GTK_NATIVE(c.win)) : nullptr;
	if (!c.handle.empty() && s != nullptr && GDK_IS_WAYLAND_TOPLEVEL(s)) {
#if GTK_CHECK_VERSION(4, 12, 0)
		gdk_wayland_toplevel_drop_exported_handle(GDK_TOPLEVEL(s), c.handle.c_str());
#else
		gdk_wayland_toplevel_unexport_handle(GDK_TOPLEVEL(s));
#endif
	}
#endif
	if (c.win != nullptr && !by_user)
		gtk_window_destroy(c.win);
	check_idle();
}

/* Shown: its handle exported (xdg-foreign), the hub answered with it.
 * Only once its first frame is drawn: the compositor has mapped it before
 * the export reaches it (one connection, in order), and a chooser can only
 * attach to a window that's mapped. */
void card_export(GtkWidget *w) {
	std::string id = static_cast<const char *>(g_object_get_data(G_OBJECT(w), "wb-card"));
	if (auto it = g.cards.find(id); it == g.cards.end() || it->second.pending == nullptr)
		return;  /* (mapped again: its handle given already) */
#ifdef GDK_WINDOWING_WAYLAND
	GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(w));
	if (s != nullptr && GDK_IS_WAYLAND_TOPLEVEL(s) &&
			gdk_wayland_toplevel_export_handle(GDK_TOPLEVEL(s), [](GdkToplevel *, const char *handle, gpointer d) {
		auto it = g.cards.find(static_cast<const char *>(d));
		if (it == g.cards.end() || it->second.pending == nullptr || handle == nullptr)
			return;
		it->second.handle = handle;
		std::string parent = std::string("wayland:") + handle;
		g_dbus_method_invocation_return_value(std::exchange(it->second.pending, nullptr),
				g_variant_new("(ss)", it->first.c_str(), parent.c_str()));
	}, g_strdup(id.c_str()), g_free))
		return;
#endif
	/* (no parent to give the chooser: no card) */
	auto it = g.cards.find(id);
	if (it != g.cards.end() && it->second.pending != nullptr)
		g_dbus_method_invocation_return_error(std::exchange(it->second.pending, nullptr), G_DBUS_ERROR,
				G_DBUS_ERROR_NOT_SUPPORTED, "its window can't be a file chooser's parent here (not Wayland)");
	card_end(id, false);
}

void card_painted(GdkFrameClock *clock, gpointer w) {
	g_signal_handlers_disconnect_by_func(clock, reinterpret_cast<gpointer>(card_painted), w);  /* (once) */
	card_export(GTK_WIDGET(w));
}

void card_mapped(GtkWidget *w, gpointer) {
	GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(w));
	GdkFrameClock *clock = s != nullptr ? gdk_surface_get_frame_clock(s) : nullptr;
	if (clock == nullptr)
		return card_export(w);
	/* (after its first paint; dropped with the window) */
	g_signal_connect_object(clock, "after-paint", G_CALLBACK(card_painted), w, G_CONNECT_DEFAULT);
}

void open_pick_card(const std::string &prompt, const std::string &from, bool save, GDBusMethodInvocation *inv) {
	std::string id = std::format("card{}", g.next_card++);
	Card &c = g.cards[id];
	c.pending = inv;
	c.win = new_window(save ? _("Save a File for an Assistant") : _("Choose a File for an Assistant"), 420, -1);
	g_object_set_data_full(G_OBJECT(c.win), "wb-card", g_strdup(id.c_str()), g_free);
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_add_css_class(page, "wb-agent-page");
	gtk_box_append(GTK_BOX(page), label(from_line(from), "wb-agent-from"));
	gtk_box_append(GTK_BOX(page), label(!prompt.empty() ? prompt : save ? _("Where to save a file")
			: _("A file"), "wb-agent-prompt"));
	gtk_box_append(GTK_BOX(page), label(save
			? _("Pick where to save in the file chooser over this card: the assistant gets that place.")
			: _("Pick a file in the file chooser over this card: the assistant gets that file."),
			"wb-agent-note"));
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(row, GTK_ALIGN_END);
	GtkWidget *cancel = gtk_button_new_with_mnemonic(_("_Cancel"));
	g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_close), c.win);
	gtk_box_append(GTK_BOX(row), cancel);
	gtk_box_append(GTK_BOX(page), row);
	gtk_window_set_child(c.win, page);
	g_signal_connect(c.win, "close-request", G_CALLBACK(+[](GtkWindow *w, gpointer) -> gboolean {
		card_end(static_cast<const char *>(g_object_get_data(G_OBJECT(w), "wb-card")), true);
		return FALSE;
	}), nullptr);
	g_signal_connect(c.win, "map", G_CALLBACK(card_mapped), nullptr);
	GtkEventController *keys = gtk_shortcut_controller_new();
	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(
			gtk_keyval_trigger_new(GDK_KEY_Escape, static_cast<GdkModifierType>(0)),
			gtk_named_action_new("window.close")));
	gtk_widget_add_controller(GTK_WIDGET(c.win), keys);
	check_idle();
	gtk_window_present(c.win);
}

void output_append(Output &o, const std::string &text) {
	if (o.win == nullptr)
		return;
	GtkTextIter end;
	gtk_text_buffer_get_end_iter(o.buf, &end);
	gtk_text_buffer_insert(o.buf, &end, text.c_str(), -1);
	if (int extra = gtk_text_buffer_get_char_count(o.buf) - kOutputMaxChars; extra > 0) {
		GtkTextIter s, e;
		gtk_text_buffer_get_start_iter(o.buf, &s);
		gtk_text_buffer_get_iter_at_offset(o.buf, &e, extra);
		gtk_text_buffer_delete(o.buf, &s, &e);
	}
}

void set_bar(GtkWidget *bar, double fraction, const std::string &text) {
	gtk_widget_set_visible(bar, TRUE);
	gtk_progress_bar_set_text(GTK_PROGRESS_BAR(bar), text.empty() ? nullptr : text.c_str());
	if (fraction < 0)
		gtk_progress_bar_pulse(GTK_PROGRESS_BAR(bar));
	else
		gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), std::min(fraction, 1.0));
}

void progress_gone(const std::string &id) {
	auto it = g.progress.find(id);
	if (it == g.progress.end())
		return;
	if (it->second.pulse != 0)
		g_source_remove(it->second.pulse);
	if (it->second.done != 0)
		g_source_remove(it->second.done);
	if (it->second.win != nullptr)
		gtk_window_destroy(it->second.win);
	g.progress.erase(it);
	check_idle();
}

void progress(const std::string &id, double fraction, const std::string &text, const std::string &from) {
	if (auto o = g.outputs.find(id); o != g.outputs.end()) {
		if (o->second.win != nullptr)
			set_bar(o->second.bar, fraction, text);
		return;
	}
	Progress &p = g.progress[id];
	if (p.win == nullptr) {
		p.win = new_window(_("Progress from an assistant"), 400, -1);
		gtk_window_set_resizable(p.win, FALSE);
		g_object_set_data_full(G_OBJECT(p.win), "wb-progress", g_strdup(id.c_str()), g_free);
		GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
		gtk_widget_add_css_class(page, "wb-agent-page");
		gtk_box_append(GTK_BOX(page), label(from_line(from), "wb-agent-from"));
		p.label = label("", nullptr);
		gtk_box_append(GTK_BOX(page), p.label);
		p.bar = gtk_progress_bar_new();
		gtk_box_append(GTK_BOX(page), p.bar);
		GtkWidget *hide = gtk_button_new_with_mnemonic(_("_Hide"));
		gtk_widget_set_halign(hide, GTK_ALIGN_END);
		g_signal_connect_swapped(hide, "clicked", G_CALLBACK(gtk_window_close), p.win);
		gtk_box_append(GTK_BOX(page), hide);
		gtk_window_set_child(p.win, page);
		g_signal_connect(p.win, "close-request", G_CALLBACK(+[](GtkWindow *w, gpointer) -> gboolean {
			/* Hidden: later updates show it again. */
			std::string id = static_cast<const char *>(g_object_get_data(G_OBJECT(w), "wb-progress"));
			if (auto it = g.progress.find(id); it != g.progress.end())
				it->second.win = nullptr;
			progress_gone(id);
			return FALSE;
		}), nullptr);
		gtk_window_present(p.win);
	}
	gtk_label_set_text(GTK_LABEL(p.label), text.c_str());
	gtk_widget_set_visible(p.label, !text.empty());
	set_bar(p.bar, fraction, "");
	if (fraction < 0 && p.pulse == 0) {
		p.pulse = g_timeout_add(120, [](gpointer d) -> gboolean {
			gtk_progress_bar_pulse(GTK_PROGRESS_BAR(d));
			return G_SOURCE_CONTINUE;
		}, p.bar);
	} else if (fraction >= 0 && p.pulse != 0) {
		g_source_remove(p.pulse);
		p.pulse = 0;
	}
	if (fraction >= 1 && p.done == 0) {
		gtk_label_set_text(GTK_LABEL(p.label), text.empty() ? _("Done") : text.c_str());
		gtk_widget_set_visible(p.label, TRUE);
		p.done = g_timeout_add(kProgressDoneMs, [](gpointer d) -> gboolean {
			std::string id = static_cast<const char *>(d);
			if (auto it = g.progress.find(id); it != g.progress.end())
				it->second.done = 0;
			progress_gone(id);
			return G_SOURCE_REMOVE;
		}, g_strdup(id.c_str()));
		/* (the id's copy is leaked only if it's still pending at exit) */
	}
	check_idle();
}

/* --- D-Bus -------------------------------------------------------------- */

std::string opt_str(GVariant *opts, const char *key) {
	const char *s = nullptr;
	return g_variant_lookup(opts, key, "&s", &s) && s != nullptr ? s : "";
}

bool opt_bool(GVariant *opts, const char *key) {
	gboolean b = FALSE;
	return g_variant_lookup(opts, key, "b", &b) && b;
}

void on_request_method(GDBusConnection *, const char *, const char *path, const char *, const char *method,
		GVariant *, GDBusMethodInvocation *inv, gpointer) {
	if (g_strcmp0(method, "Close") != 0)
		return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "%s", method);
	g_dbus_method_invocation_return_value(inv, nullptr);
	std::string p = path;
	finish(p.substr(strlen(kRequestPrefix)), 2, nullptr);
}

void add_prompt(std::unique_ptr<Prompt> p, GVariant *opts, GDBusMethodInvocation *inv) {
	p->token = opt_str(opts, "handle_token");
	if (p->token.empty() || !g_variant_is_object_path((std::string(kRequestPrefix) + p->token).c_str()))
		return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
				"no usable handle_token");
	if (g.prompts.contains(p->token))
		return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
				"request %s is open already", p->token.c_str());
	p->path = kRequestPrefix + p->token;
	p->from = opt_str(opts, "from");
	std::string flow = opt_str(opts, "flow");
	p->flow_key = flow.empty() ? "#" + p->token : "f:" + flow;
	static const GDBusInterfaceVTable request_vtable = {on_request_method, nullptr, nullptr, {nullptr}};
	wb::GErrorPtr err;
	p->reg = g_dbus_connection_register_object(g.conn, p->path.c_str(), g.request_iface, &request_vtable,
			nullptr, nullptr, wb::out_ptr(err));
	if (p->reg == 0)
		return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "%s", err->message);
	guint32 seconds = 0;
	if (g_variant_lookup(opts, "timeout", "u", &seconds) && seconds > 0)
		p->timeout = g_timeout_add_seconds(seconds, [](gpointer d) -> gboolean {
			std::string token = static_cast<const char *>(d);
			if (auto it = g.prompts.find(token); it != g.prompts.end())
				it->second->timeout = 0;
			finish(token, 2, nullptr);
			return G_SOURCE_REMOVE;
		}, g_strdup(p->token.c_str()));
	g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", p->path.c_str()));
	std::string token = p->token, key = p->flow_key;
	g.prompts[token] = std::move(p);
	Flow &f = g.flows[key];
	f.queue.push_back(token);
	if (f.queue.size() == 1)
		show_front(key);
	check_idle();
}

void on_method(GDBusConnection *, const char *, const char *, const char *, const char *method,
		GVariant *params, GDBusMethodInvocation *inv, gpointer) {
	std::string m = method;
	if (m == "Ask") {
		const char *prompt = nullptr;
		GVariant *opts = nullptr;
		g_variant_get(params, "(&s@a{sv})", &prompt, &opts);
		wb::GVariantPtr o(opts);
		auto p = std::make_unique<Prompt>();
		p->kind = Kind::Ask;
		p->text = prompt;
		p->def = opt_str(opts, "default");
		p->secret = opt_bool(opts, "secret");
		add_prompt(std::move(p), opts, inv);
	} else if (m == "Choose") {
		const char *prompt = nullptr;
		GVariant *items = nullptr, *opts = nullptr;
		g_variant_get(params, "(&s@a(ss)@a{sv})", &prompt, &items, &opts);
		wb::GVariantPtr i(items), o(opts);
		auto p = std::make_unique<Prompt>();
		p->kind = Kind::Choose;
		p->text = prompt;
		GVariantIter it;
		g_variant_iter_init(&it, items);
		const char *id = nullptr, *text = nullptr;
		while (g_variant_iter_next(&it, "(&s&s)", &id, &text))
			p->items.emplace_back(id, text);
		if (p->items.empty())
			return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
					"nothing to choose from");
		p->multiple = opt_bool(opts, "multiple");
		GVariant *defs = g_variant_lookup_value(opts, "default", G_VARIANT_TYPE("as"));
		if (defs != nullptr) {
			wb::GVariantPtr d(defs);
			g_variant_iter_init(&it, defs);
			const char *s = nullptr;
			while (g_variant_iter_next(&it, "&s", &s))
				p->defs.emplace_back(s);
		}
		add_prompt(std::move(p), opts, inv);
	} else if (m == "Form") {
		const char *title = nullptr, *schema = nullptr;
		GVariant *opts = nullptr;
		g_variant_get(params, "(&s&s@a{sv})", &title, &schema, &opts);
		wb::GVariantPtr o(opts);
		auto p = std::make_unique<Prompt>();
		p->kind = Kind::Form;
		p->text = title;
		if (auto why = parse_form(schema, p->fields))
			return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
					"not a form: %s", why->c_str());
		p->schema = schema;
		add_prompt(std::move(p), opts, inv);
	} else if (m == "OpenOutput") {
		const char *title = nullptr;
		GVariant *opts = nullptr;
		g_variant_get(params, "(&s@a{sv})", &title, &opts);
		wb::GVariantPtr o(opts);
		std::string id = std::format("out{}", g.next_output++);
		g.outputs[id].flow = opt_str(opts, "flow");
		open_output_window(id, title, opt_str(opts, "from"));
		g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", id.c_str()));
		check_idle();
	} else if (m == "Append" || m == "CloseOutput") {
		const char *id = nullptr, *text = "";
		if (m == "Append")
			g_variant_get(params, "(&s&s)", &id, &text);
		else
			g_variant_get(params, "(&s)", &id);
		auto it = g.outputs.find(id);
		if (it == g.outputs.end())
			return g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
					"no output %s", id);
		if (m == "Append") {
			output_append(it->second, text);
		} else {
			it->second.closed = true;
			if (it->second.win != nullptr)
				output_status(it->second);
			else
				g.outputs.erase(it);
		}
		g_dbus_method_invocation_return_value(inv, nullptr);
		check_idle();
	} else if (m == "OpenPickCard") {
		const char *prompt = nullptr;
		GVariant *opts = nullptr;
		g_variant_get(params, "(&s@a{sv})", &prompt, &opts);
		wb::GVariantPtr o(opts);
		gboolean save = FALSE;
		g_variant_lookup(opts, "save", "b", &save);
		open_pick_card(prompt, opt_str(opts, "from"), save, inv);  /* (answered once shown) */
	} else if (m == "ClosePickCard") {
		const char *id = nullptr;
		g_variant_get(params, "(&s)", &id);
		card_end(id, false);
		g_dbus_method_invocation_return_value(inv, nullptr);
	} else if (m == "Progress") {
		const char *id = nullptr, *text = nullptr;
		double fraction = 0;
		g_variant_get(params, "(&sd&s)", &id, &fraction, &text);
		progress(id, fraction, text, "");
		g_dbus_method_invocation_return_value(inv, nullptr);
	} else if (m == "CloseAll") {
		const char *flow = nullptr;
		g_variant_get(params, "(&s)", &flow);
		std::string want = flow;
		g_dbus_method_invocation_return_value(inv, nullptr);
		std::vector<std::string> tokens;
		for (const auto &[token, p] : g.prompts)
			if (want.empty() || p->flow_key == "f:" + want)
				tokens.push_back(token);
		for (const std::string &t : tokens)
			finish(t, 2, nullptr);
		std::vector<std::string> outs;
		for (const auto &[id, o] : g.outputs)
			if (want.empty() || o.flow == want)
				outs.push_back(id);
		for (const std::string &id : outs) {
			Output &o = g.outputs[id];
			o.closed = true;
			if (o.win != nullptr)
				output_status(o);
			else
				g.outputs.erase(id);
		}
		if (want.empty()) {
			std::vector<std::string> ids;
			for (const auto &[id, p] : g.progress)
				ids.push_back(id);
			for (const std::string &id : ids)
				progress_gone(id);
		}
		check_idle();
	} else {
		g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "%s", method);
	}
}

GVariant *on_get(GDBusConnection *, const char *, const char *, const char *, const char *prop, GError **err,
		gpointer) {
	if (g_strcmp0(prop, "Kinds") != 0) {
		g_set_error(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "%s", prop);
		return nullptr;
	}
	const char *kinds[] = {"ask", "choose", "form", "output", "progress", nullptr};
	return g_variant_new_strv(kinds, -1);
}

}  // namespace

int main(int argc, char **argv) {
	setlocale(LC_ALL, "");
	bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
	bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
	textdomain(GETTEXT_PACKAGE);
	if (argc > 1) {
		g_printerr("usage: %s (started by the agent hub, its socket on standard input)\n", argv[0]);
		return 2;
	}
	g_set_prgname(kAppId);
	g_set_application_name(_("Agent UI"));
	gtk_init();
	wb::GObjectPtr<GtkCssProvider> css(gtk_css_provider_new());
#if GTK_CHECK_VERSION(4, 12, 0)
	gtk_css_provider_load_from_string(css.get(), kCss);
#else
	gtk_css_provider_load_from_data(css.get(), kCss, -1);
#endif
	gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css.get()),
			GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

	wb::GErrorPtr err;
	wb::GObjectPtr<GSocket> sock(g_socket_new_from_fd(0, wb::out_ptr(err)));
	if (!sock) {
		g_printerr("waybox-agent-ui: standard input isn't the hub's socket: %s\n", err->message);
		return 2;
	}
	wb::GObjectPtr<GSocketConnection> sc(g_socket_connection_factory_create_connection(sock.get()));
	g.conn = g_dbus_connection_new_sync(G_IO_STREAM(sc.get()), nullptr,
			G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, wb::out_ptr(err));
	if (g.conn == nullptr) {
		g_printerr("waybox-agent-ui: no D-Bus with the hub: %s\n", err->message);
		return 1;
	}
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(kAgentUiXml, wb::out_ptr(err));
	GDBusNodeInfo *request = g_dbus_node_info_new_for_xml(kRequestXml, nullptr);
	if (node == nullptr || request == nullptr) {
		g_printerr("waybox-agent-ui: its interface didn't parse\n");
		return 1;
	}
	g.request_iface = request->interfaces[0];
	static const GDBusInterfaceVTable vtable = {on_method, on_get, nullptr, {nullptr}};
	if (g_dbus_connection_register_object(g.conn, kPath, node->interfaces[0], &vtable, nullptr, nullptr,
			wb::out_ptr(err)) == 0) {
		g_printerr("waybox-agent-ui: %s\n", err->message);
		return 1;
	}
	g.loop = g_main_loop_new(nullptr, FALSE);
	g_signal_connect(g.conn, "closed", G_CALLBACK(+[](GDBusConnection *, gboolean, GError *, gpointer) {
		g_main_loop_quit(g.loop);  /* (the hub gone: so are its requests) */
	}), nullptr);
	check_idle();
	g_main_loop_run(g.loop);
	g_main_loop_unref(g.loop);
	g_dbus_node_info_unref(node);
	g_dbus_node_info_unref(request);
	g_object_unref(g.conn);
	return 0;
}
