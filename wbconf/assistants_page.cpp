/*
 * The Assistants page: agent tools on or off, the assistants connected and
 * bound, and "Add assistant" (doc/agent-tools.md, "Binding an agent to a
 * profile", "Agent integrations").
 *
 * Nothing here raises power by itself: binding is proposed to the hub
 * (Propose, kind binding), and only the compositor's confirmation, answered
 * by the user, makes it. Once the binding shows in the hub's Bindings, the
 * page writes the agent's configuration from its integration file: its
 * McpAdd= command run (never by a shell), or its McpConfig= JSON edited in
 * place (the old one kept as .bak). Revoking lowers power: at once.
 */
#include <gio/gdesktopappinfo.h>
#include "wbconf_ui.hpp"

#include <gio/gio.h>
#include <gtk/gtk.h>

#include <ranges>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "waybox/find_ptr.hpp"

#include "waybox/numbers.hpp"
#include "waybox/agent_clients.hpp"
#include "waybox/assistant_setup.hpp"
#include "waybox/agent_settings_files.hpp"
#include "waybox/atomic_file.hpp"
#include "waybox/glib_ptr.hpp"
#include "waybox/ini_doc.hpp"
#include "waybox/parse.hpp"
#include "../agent/ui_choice.hpp"

namespace fs = std::filesystem;

namespace wbconf {

namespace {

constexpr const char *kHub = "org.waybox.AgentHub1";
constexpr const char *kHubPath = "/org/waybox/AgentHub1";
/* The profiles, as GTK takes a list of strings (ended by a null), and as
 * the page counts them (without it). */
constexpr const char *kProfileStrings[] = {"safe", "trusted", "full", nullptr};
constexpr std::span<const char *const> kProfiles(kProfileStrings, std::size(kProfileStrings) - 1);

/* A record of the hub's (a{sv}): its strings, by key. */
using Record = std::unordered_map<std::string, std::string>;

std::vector<Record> records(GVariant *v) {
	std::vector<Record> out;
	if (v == nullptr || !g_variant_is_of_type(v, G_VARIANT_TYPE("aa{sv}")))
		return out;
	GVariantIter it;
	g_variant_iter_init(&it, v);
	GVariant *dict = nullptr;
	while ((dict = g_variant_iter_next_value(&it)) != nullptr) {
		wb::GVariantPtr held(dict);
		Record r;
		GVariantIter kv;
		g_variant_iter_init(&kv, dict);
		const char *key = nullptr;
		GVariant *value = nullptr;
		while (g_variant_iter_next(&kv, "{&sv}", &key, &value)) {
			wb::GVariantPtr v_held(value);
			if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING))
				r[key] = g_variant_get_string(value, nullptr);
			else if (g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN))
				r[key] = g_variant_get_boolean(value) ? "true" : "";
			else if (g_variant_is_of_type(value, G_VARIANT_TYPE_INT64))
				r[key] = std::to_string(g_variant_get_int64(value));
			else if (g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32))
				r[key] = std::to_string(g_variant_get_uint32(value));
			else if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING_ARRAY)) {
				std::string joined;  /* (", " between) */
				GVariantIter strs;
				g_variant_iter_init(&strs, value);
				const char *one = nullptr;
				while (g_variant_iter_next(&strs, "&s", &one))
					joined += (joined.empty() ? "" : ", ") + std::string(one);
				r[key] = joined;
			}
		}
		out.push_back(std::move(r));
	}
	return out;
}

/* An "Add assistant" waiting for the user's confirmation, then for its
 * binding to show. */
struct Pending {
	std::string app_id;  /* "" : an agent nothing describes */
	std::string label, profile;
	bool shell_off = false;
	std::unordered_set<std::string> before;  /* the bindings there already */
};

struct Page {
	Ui *ui = nullptr;
	GtkWidget *box = nullptr;
	GtkSwitch *enabled = nullptr;
	GtkWidget *hub_note = nullptr;
	GtkWidget *connected = nullptr;
	GtkWidget *bound = nullptr;
	GtkDropDown *client = nullptr;
	GtkEntry *name = nullptr;
	GtkDropDown *profile = nullptr;
	GtkCheckButton *shell_off = nullptr;
	GtkWidget *add = nullptr;
	GtkWidget *stop = nullptr;
	GtkWidget *status = nullptr;
	bool updating = false;
	std::vector<wb::AgentClient> clients;  /* the dropdown's, then "Another assistant" */
	wb::GObjectPtr<GDBusProxy> hub;
	std::optional<Pending> pending;
	std::vector<Record> bindings, agents;
	std::vector<Record> shared;  /* windows shared by "Ask AI about this window" */
	GtkWidget *shared_heading = nullptr, *shared_box = nullptr;
	std::vector<Record> mutes;  /* programs the user said not to be asked by, a while */
	GtkWidget *mutes_heading = nullptr, *mutes_box = nullptr;
	std::vector<Record> window_mutes;  /* assistants whose windows the user muted (WindowMutes) */
	std::vector<std::string> muted_rows;  /* connected agents' ids shown with their windows muted */
	GtkWidget *window_mutes_heading = nullptr, *window_mutes_box = nullptr;
	std::vector<Record> providers;  /* programs offering tools (the hub's Providers) */
	/* Agent UI, per kind ([Agent UI]): its dropdown, and what each of its
	 * entries writes ("": automatic, "off", a provider's Id). */
	GtkWidget *ui_grid = nullptr;
	/* Shown when the user's settings.ini doesn't count: that, and why. */
	std::string warned;  /* the warning in the window's status line */
	GtkWidget *managed = nullptr, *managed_why = nullptr;
	GtkWidget *enabled_word = nullptr;  /* then: "On" or "Off" (a gray switch hardly shows it) */
	std::unordered_map<std::string, GtkDropDown *> ui_drops;
	std::unordered_map<std::string, GtkSwitch *> dbus_switches;  /* per interface listed */
	std::unordered_map<std::string, std::vector<std::string>> ui_values;
	GtkWidget *providers_box = nullptr;  /* a list box, framed */
	std::unordered_set<std::string> open_providers;  /* unfolded rows, kept across refreshes */
	std::unordered_map<std::string, wb::GVariantPtr> tools_of;  /* ProviderDetails, as answered */
	std::unordered_map<std::string, GtkWidget *> tools_boxes;  /* each row's tools box, now */
	/* The D-Bus interfaces on the bus (waybox-dbus-tools --list-interfaces),
	 * to turn on for assistants: name, the programs providing it, sizes. */
	struct Interface {
		std::string name;
		std::vector<std::string> services;
		int methods = 0, properties = 0;
	};
	std::vector<Interface> interfaces;
	bool scanned = false, scanning = false;
	/* Stop asked, Stopped not seen yet (shown so: not claimed done) */
	bool stopping = false;
	GtkWidget *dbus_box = nullptr, *dbus_scan = nullptr;
	/* What each binding was added for (its id -> app id): to remove it from
	 * the agent's configuration when it's revoked. */
	std::unordered_map<std::string, std::string> added_for;
	/* A connected agent's Bind form, while it's open (its popover, its name
	 * field): the list it's in isn't rebuilt under the user meanwhile, only
	 * once it closes (`connected_stale`). The forms, by connection id. */
	GtkWidget *bind_open = nullptr;
	bool connected_stale = false;
	unsigned connected_fills = 0;  /* (the list rebuilt: for the tests) */
	std::unordered_map<std::string, std::pair<GtkWidget *, GtkWidget *>> bind_forms;  /* menu button, entry */
};

Page *current = nullptr;

std::string config_dir() {
	return std::string(g_get_user_config_dir()) + "/agents/tools";
}

std::string state_file() {
	return std::string(g_get_user_state_dir()) + "/wbconf/assistants.ini";
}

constexpr size_t kMaxIni = 1 << 20;

/* An INI file changed, one the user may write or link to: the rest of it
 * kept, a link kept a link, and one that's there but can't be read left
 * as it is. "", or why it wasn't changed. */
std::string edit_ini(const std::string &path, const std::function<void(wb::ini::Document &)> &change) {
	std::string why;
	auto file = wb::file_to_edit(path, kMaxIni, &why);
	if (!file)
		return why;
	auto doc = wb::ini::Document::parse(file->text);
	change(doc);
	g_mkdir_with_parents(std::filesystem::path(path).parent_path().c_str(), 0700);
	return wb::write_file_atomic(file->target, doc.text(), &why) ? "" : why;
}

void load_added(Page *p) {
	wb::GCharPtr text;
	if (!g_file_get_contents(state_file().c_str(), wb::out_ptr(text), nullptr, nullptr))
		return;
	auto doc = wb::ini::Document::parse(text.get());
	for (const auto &[id, app] : doc.entries("Added"))
		p->added_for[id] = app;
}

/* One noted ("" app: not any more); the others stay as the file has them.
 * "", or why it couldn't be. */
std::string save_added(Page *p, const std::string &id, const std::string &app) {
	if (app.empty())
		p->added_for.erase(id);
	else
		p->added_for[id] = app;
	return edit_ini(state_file(), [&](wb::ini::Document &doc) {
		if (app.empty())
			doc.remove("Added", id);
		else
			doc.set("Added", id, app);
	});
}

/* Agent tools on: Enabled= from the first settings file that sets it, as
 * Waybox reads it (a file that can't be read: off). */
bool tools_enabled() {
	for (const std::string &path : wb::agent_settings_files().by_preference()) {
		std::error_code ec;
		if (std::filesystem::is_fifo(path, ec))
			return false;  /* (opening it would wait for a writer) */
		wb::GKeyFilePtr kf(g_key_file_new());
		wb::GErrorPtr err;
		if (!g_key_file_load_from_file(kf.get(), path.c_str(), G_KEY_FILE_NONE, wb::out_ptr(err))) {
			if (!g_error_matches(err.get(), G_FILE_ERROR, G_FILE_ERROR_NOENT))
				return false;
		} else if (g_key_file_has_key(kf.get(), "Agent Tools", "Enabled", nullptr)) {
			return g_key_file_get_boolean(kf.get(), "Agent Tools", "Enabled", nullptr);
		}
	}
	return false;
}

/* Said at the page's end, by Add; a warning in the window's status line
 * too, until the next message, since what was clicked may be far above. */
void set_status(Page *p, const std::string &text, bool warning = false) {
	gtk_label_set_text(GTK_LABEL(p->status), text.c_str());
	if (GtkLabel *window = p->ui->status; window != nullptr) {
		if (warning) {
			wbconf::set_status(p->ui, text);
		} else if (!p->warned.empty() && p->warned == gtk_label_get_text(window)) {
			wbconf::set_status(p->ui, "");
			refresh_save_state(p->ui);
		}
		p->warned = warning ? text : "";
	}
	if (warning)
		gtk_widget_add_css_class(p->status, "warning");
	else
		gtk_widget_remove_css_class(p->status, "warning");
}

void refresh(Page *p);

const wb::AgentClient *client_of(Page *p, const std::string &app_id) {
	return wb::find_ptr(p->clients, app_id, &wb::AgentClient::app_id);
}

bool installed(const wb::AgentClient &c) {
	if (c.sandboxed())
		return true;  /* (its desktop file is there) */
	return !c.binary.empty() && wb::GCharPtr(g_find_program_in_path(c.binary.c_str())) != nullptr;
}

/* A command of the agent's, run without a shell: its exit, and what it
 * said if it failed. */
bool run(const std::vector<std::string> &argv, std::string *why) {
	std::vector<char *> args;
	for (const std::string &a : argv)
		args.push_back(const_cast<char *>(a.c_str()));
	args.push_back(nullptr);
	wb::GCharPtr err_text;
	gint status = 0;
	wb::GErrorPtr err;
	if (!g_spawn_sync(nullptr, args.data(), nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr,
			nullptr, wb::out_ptr(err_text), &status, wb::out_ptr(err))) {
		*why = err->message;
		return false;
	}
	if (!g_spawn_check_wait_status(status, nullptr)) {
		std::string said = err_text ? g_strstrip(err_text.get()) : "";
		*why = std::format("{} failed{}{}", argv.front(), said.empty() ? "" : ": ", said);
		return false;
	}
	return true;
}

/* Its own command tool turned off (ShellOff=), run as the agent runs: a
 * sandboxed app's in its sandbox. True if there's none to run. */
bool turn_shell_off(const wb::AgentClient &c, const std::vector<std::string> &shim,
		std::string *why) {
	if (c.shell_off.empty())
		return true;
	auto argv = wb::agent_command_for(c, c.shell_off, shim);
	if (!argv) {
		*why = "ShellOff=: " + c.shell_off;
		return false;
	}
	return run(*argv, why);
}

/* The agent's configuration made to name the binding's token file. */
bool configure(Page *p, const wb::AgentClient &c, const std::string &token_file,
		bool shell_off, std::string *why) {
	if (c.sandboxed()) {
		/* (it connects through the portal: nothing to add; the reader drops
		 * its server commands) */
		*why = _("it's a sandboxed app: it asks to connect when it first does");
		return false;
	}
	const std::vector<std::string> shim = wb::assistant::shim_words(token_file);
	if (!c.mcp_add.empty()) {
		auto argv = wb::agent_command(c.mcp_add, shim, {},
				wb::assistant::server_entry_line(c.mcp_entry, shim).value_or(""));
		if (!argv) {
			*why = "McpAdd=: " + c.mcp_add;
			return false;
		}
		if (!run(*argv, why))
			return false;
	} else if (!c.mcp_config.empty()) {
		std::string path = wb::assistant::expand_home(c.mcp_config, g_get_home_dir());
		auto file = wb::file_to_edit(path, 4 << 20, why);
		if (!file)
			return false;
		auto edited = wb::assistant::add_server(file->text, c.mcp_key, shim, c.mcp_entry);
		if (!edited) {
			*why = wb::printf_string(_("%s: not JSON wbconf can add to"), path.c_str());
			return false;
		}
		/* (the copy as private as the file: these may hold keys) */
		if (!file->text.empty() && !wb::write_file_atomic(file->target + ".bak", file->text, why, file->mode))
			return false;
		g_mkdir_with_parents(fs::path(path).parent_path().c_str(), 0700);
		if (!wb::write_file_atomic(file->target, *edited, why))
			return false;
	} else {
		*why = _("its description says neither how to add a server nor where its file is");
		return false;
	}
	if (shell_off && !turn_shell_off(c, shim, why))
		return false;
	(void) p;
	return true;
}

void unconfigure(const wb::AgentClient &c) {
	if (c.sandboxed())
		return;  /* (nothing of its was run or written) */
	std::string ignored;
	if (!c.mcp_remove.empty()) {
		if (auto argv = wb::agent_command(c.mcp_remove, {}))
			run(*argv, &ignored);
	} else if (!c.mcp_config.empty()) {
		std::string path = wb::assistant::expand_home(c.mcp_config, g_get_home_dir());
		if (auto file = wb::file_to_edit(path, 4 << 20, &ignored))
			if (auto edited = wb::assistant::remove_server(file->text, c.mcp_key); edited && *edited != file->text)
				wb::write_file_atomic(file->target, *edited, nullptr);
	}
}

/* An xdg-activation token for the act being handled now (the click or
 * key that asked): the compositor tells the hub whether it came from the
 * user's own act (RedeemActivation). "" if the toolkit can't make one. */
std::string activation_token() {
	GdkDisplay *display = gdk_display_get_default();
	if (display == nullptr)
		return {};
	wb::GObjectPtr<GdkAppLaunchContext> ctx(gdk_display_get_app_launch_context(display));
	wb::GCharPtr id(g_app_launch_context_get_startup_notify_id(G_APP_LAUNCH_CONTEXT(ctx.get()), nullptr, nullptr));
	return id ? id.get() : "";
}

void propose(Page *p, GVariant *change) {
	/* With the act's token: the user's own act is shown, not counted. */
	wb::GVariantPtr held(g_variant_ref_sink(change));
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	GVariantIter it;
	g_variant_iter_init(&it, held.get());
	const char *key = nullptr;
	GVariant *value = nullptr;
	while (g_variant_iter_next(&it, "{&sv}", &key, &value)) {
		g_variant_builder_add(&b, "{sv}", key, value);
		g_variant_unref(value);
	}
	if (std::string token = activation_token(); !token.empty())
		g_variant_builder_add(&b, "{sv}", "activation_token", g_variant_new_string(token.c_str()));
	change = g_variant_builder_end(&b);
	/* (refused: the hub's reason shown, not a card that never comes) */
	g_dbus_proxy_call(p->hub.get(), "Propose", g_variant_new("(@a{sv})", change),
			G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
		wb::GErrorPtr err;
		wb::GVariantPtr r{g_dbus_proxy_call_finish(G_DBUS_PROXY(src), res, wb::out_ptr(err))};
		auto *p = static_cast<Page *>(d);
		if (!r && current == p) {
			g_dbus_error_strip_remote_error(err.get());
			set_status(p, wb::printf_string(_("Waybox didn't ask: %s"), err->message), true);
		}
	}, p);
}

GVariant *binding_change(const std::string &profile, const std::string &label,
		const std::string &connection = {}, const std::string &integration = {}) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", "kind", g_variant_new_string("binding"));
	g_variant_builder_add(&b, "{sv}", "profile", g_variant_new_string(profile.c_str()));
	g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(label.c_str()));
	if (!connection.empty())
		g_variant_builder_add(&b, "{sv}", "connection", g_variant_new_string(connection.c_str()));
	/* (the agent it's set up for: its description's app id, kept with the
	 * binding to find its Ask= and the rest) */
	if (!integration.empty())
		g_variant_builder_add(&b, "{sv}", "integration", g_variant_new_string(integration.c_str()));
	return g_variant_builder_end(&b);
}

std::string chosen_profile(Page *p) {
	guint i = gtk_drop_down_get_selected(p->profile);
	return i < std::size(kProfiles) ? kProfiles[i] : "safe";
}

/* A binding has that label (the hub refuses a second one). */
bool label_taken(Page *p, const std::string &label) {
	return std::ranges::any_of(p->bindings, [&](const Record &b) {
		return b.contains("label") && b.at("label") == label;
	});
}

void start_add(Page *p) {
	if (!p->hub || wb::GCharPtr(g_dbus_proxy_get_name_owner(p->hub.get())) == nullptr) {
		set_status(p, _("Turn agent tools on first."), true);
		return;
	}
	std::string label = gtk_editable_get_text(GTK_EDITABLE(p->name));
	if (label.empty()) {
		set_status(p, _("Give it a name: it's how questions and the settings call it."), true);
		return;
	}
	if (label_taken(p, label)) {
		set_status(p, wb::printf_string(_("An assistant is named \"%s\" already: names tell them "
				"apart, so give this one another."), label.c_str()), true);
		return;
	}
	guint i = gtk_drop_down_get_selected(p->client);
	Pending pending;
	pending.app_id = i < p->clients.size() ? p->clients[i].app_id : "";
	pending.label = label;
	pending.profile = chosen_profile(p);
	pending.shell_off = gtk_check_button_get_active(p->shell_off);
	for (const Record &b : p->bindings)
		pending.before.insert(b.contains("id") ? b.at("id") : "");
	p->pending = pending;
	propose(p, binding_change(pending.profile, pending.label, {}, pending.app_id));
	set_status(p, wb::printf_string(_("Waybox asks you to confirm \"%s\" (%s): answer its card."),
			pending.label.c_str(), pending.profile.c_str()));
}

/* A new binding showed: the one asked for, if its label is. */
void finish_add(Page *p) {
	if (!p->pending)
		return;
	for (const Record &b : p->bindings) {
		auto id = b.find("id");
		auto label = b.find("label");
		if (id == b.end() || p->pending->before.contains(id->second) || label == b.end() ||
				label->second != p->pending->label)
			continue;
		Pending done = std::move(*p->pending);
		p->pending.reset();
		std::string token = b.contains("token_file") ? b.at("token_file") : "";
		const wb::AgentClient *c = client_of(p, done.app_id);
		if (c == nullptr) {
			set_status(p, wb::printf_string(_("Bound \"%s\". Add this to the assistant as a stdio MCP "
					"server: %s"), done.label.c_str(), wb::assistant::shim_line(token).c_str()));
			return;
		}
		if (c->sandboxed()) {
			std::string why;
			if (done.shell_off && !turn_shell_off(*c, {}, &why)) {
				set_status(p, wb::printf_string(_("Bound \"%s\", but %s's own command tool couldn't "
						"be turned off: %s"), done.label.c_str(), c->name.c_str(), why.c_str()), true);
				return;
			}
			set_status(p, wb::printf_string(_("Bound \"%s\". %s is a sandboxed app: it connects "
					"through the desktop's portal, nothing to set up here."), done.label.c_str(),
					c->name.c_str()));
			return;
		}
		std::string why;
		if (!configure(p, *c, token, done.shell_off, &why)) {
			set_status(p, wb::printf_string(_("Bound \"%s\", but %s couldn't be set up: %s. Add "
					"this to it as a stdio MCP server: %s"), done.label.c_str(), c->name.c_str(),
					why.c_str(), wb::assistant::shim_line(token).c_str()), true);
			return;
		}
		std::string text = wb::printf_string(_("%s is set up as \"%s\" (%s). It connects from its "
				"next start."), c->name.c_str(), done.label.c_str(), done.profile.c_str());
		if (why = save_added(p, id->second, c->app_id); !why.empty())
			text += " " + wb::printf_string(_("Revoking it later won't take it out of the "
					"assistant's settings, since that couldn't be noted: %s"), why.c_str());
		set_status(p, text, !why.empty());
		return;
	}
}

/* A connected assistant bound as it is (Propose, kind binding, with its
 * connection): Waybox's card shows its executable too. */
void bind_connected(Page *p, const std::string &connection, const std::string &label,
		const std::string &profile) {
	if (!p->hub || label.empty())
		return;
	if (label_taken(p, label)) {
		set_status(p, wb::printf_string(_("An assistant is named \"%s\" already: names tell them "
				"apart, so give this one another."), label.c_str()), true);
		return;
	}
	propose(p, binding_change(profile, label, connection));
	set_status(p, wb::printf_string(_("Waybox asks you to confirm binding \"%s\" (%s): answer "
			"its card. It uses its binding from its next start."), label.c_str(), profile.c_str()));
}

/* A muted program as its row names it: its program's name, and until when. */
std::string mute_name(const Record &m) {
	std::string text = m.contains("program") ? m.at("program") : "";
	if (m.contains("until"))
		if (auto until = wb::parse_number<int64_t>(m.at("until"))) {
			wb::GDateTimePtr t(g_date_time_new_from_unix_local(*until));
			wb::GCharPtr at(g_date_time_format(t.get(), "%H:%M"));
			text += std::string("  (") + wb::printf_string(_("until %s"), at.get()) + ")";
		}
	/* (that running program only: its mute goes when it quits) */
	return text + "  · " + _("until it quits");
}

/* "until 14:30" for unix seconds as a record has them ("" if none). */
std::string until_text(const Record &r, const char *key) {
	if (!r.contains(key))
		return "";
	auto until = wb::parse_number<int64_t>(r.at(key));
	if (!until)
		return "";
	wb::GDateTimePtr t(g_date_time_new_from_unix_local(*until));
	wb::GCharPtr at(g_date_time_format(t.get(), "%H:%M"));
	return wb::printf_string(_("until %s"), at.get());
}

/* Seconds until the next local midnight (at least a minute): "until
 * tomorrow", as the compositor's cards have it. */
int64_t until_tomorrow() {
	time_t now = time(nullptr);
	struct tm t {};
	localtime_r(&now, &t);
	t.tm_hour = 24;
	t.tm_min = t.tm_sec = 0;
	t.tm_isdst = -1;
	return std::max<int64_t>(60, static_cast<int64_t>(mktime(&t) - now));
}

void mute_windows(Page *p, const std::string &agent, int64_t seconds) {
	if (p->hub)
		g_dbus_proxy_call(p->hub.get(), "MuteWindows", g_variant_new("(sx)", agent.c_str(),
				static_cast<gint64>(time(nullptr) + seconds)), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
}

void unmute_windows(Page *p, const std::string &key) {
	if (p->hub)
		g_dbus_proxy_call(p->hub.get(), "UnmuteWindows", g_variant_new("(s)", key.c_str()),
				G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
}

/* An Unmute button for a window mute's key. */
GtkWidget *unmute_windows_button(Page *p, const std::string &key) {
	GtkWidget *button = gtk_button_new_with_label(_("Unmute"));
	gtk_widget_set_tooltip_text(button, _("Its questions, forms and notices show again"));
	g_object_set_data_full(G_OBJECT(button), "wb-key", g_strdup(key.c_str()), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
		unmute_windows(static_cast<Page *>(data), static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-key")));
	}), p);
	return button;
}

void unmute(Page *p, const std::string &key) {
	if (p->hub)
		g_dbus_proxy_call(p->hub.get(), "Unmute", g_variant_new("(s)", key.c_str()),
				G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
}

/* A provider's card asked for (Propose, kind provider): its manifest, its
 * tools or its translations, whichever it waits on; the compositor's
 * confirmation, answered by the user, approves it. */
void review_provider(Page *p, const std::string &id) {
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", "kind", g_variant_new_string("provider"));
	g_variant_builder_add(&b, "{sv}", "id", g_variant_new_string(id.c_str()));
	propose(p, g_variant_builder_end(&b));
	set_status(p, _("Waybox shows what it offers: answer there."));
}

/* A call to the hub whose outcome the page shows: `done` with its error
 * (none: done), unless the page is gone by then. */
void hub_call(Page *p, const char *method, GVariant *params,
		std::function<void(Page *, GError *)> done) {
	auto *f = new std::function<void(Page *, GError *)>(std::move(done));
	g_dbus_proxy_call(p->hub.get(), method, params, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<std::function<void(Page *, GError *)>> f(
				static_cast<std::function<void(Page *, GError *)> *>(d));
		wb::GErrorPtr err;
		wb::GVariantPtr r{g_dbus_proxy_call_finish(G_DBUS_PROXY(src), res, wb::out_ptr(err))};
		if (current == nullptr)
			return;
		(*f)(current, r ? nullptr : err.get());
	}, f);
}

/* The hub's NotSaved: done in the running hub, not written yet. */
bool not_saved(GError *err) {
	wb::GCharPtr name(err != nullptr ? g_dbus_error_get_remote_error(err) : nullptr);
	return name && g_strcmp0(name.get(), "org.waybox.AgentHub1.Error.NotSaved") == 0;
}

/* The hub's reason; `alone`: as a sentence of its own ("revoked, but…" →
 * "Revoked, but…"). */
std::string reason(GError *err, bool alone = false) {
	g_dbus_error_strip_remote_error(err);
	std::string s = err->message;
	if (alone && !s.empty())
		s[0] = static_cast<char>(g_ascii_toupper(s[0]));
	return s;
}

void refuse_provider(Page *p, const std::string &id) {
	if (!p->hub)
		return;
	hub_call(p, "RefuseProvider", g_variant_new("(s)", id.c_str()), [](Page *p, GError *err) {
		if (not_saved(err))
			set_status(p, reason(err, true), true);
		else if (err != nullptr)
			set_status(p, wb::printf_string(_("Not refused: %s"), reason(err).c_str()), true);
	});
}

/* What a provider's row says of it, and what it offers to do. */
struct ProviderRow {
	std::string status;
	std::vector<std::pair<std::string, bool>> buttons;  /* label, refuse (else review) */
};

ProviderRow provider_row(const Record &r) {
	auto get = [&](const char *k) { return r.contains(k) ? r.at(k) : std::string(); };
	std::string state = get("state"), tools = get("tools"), highest = get("highest");
	std::string offers = tools.empty() || tools == "0" ? std::string()
			: std::format(" \u00b7 {} {}, up to {}", tools, tools == "1" ? _("tool") : _("tools"), highest);
	if (!get("builtin").empty())
		return {_("Built in") + offers, {}};
	if (state == "pending")
		return {_("New or changed: offered to no assistant until you review it") + offers,
				{{_("Review…"), false}}};
	if (state == "review")
		return {_("Running: its tools wait for your review") + offers, {{_("Review Its Tools…"), false}, {_("Refuse"), true}}};
	if (state == "refused")
		return {_("Refused: offered to no assistant"), {{_("Review…"), false}}};
	ProviderRow row{(get("connected").empty() ? _("Approved (not running now)") : _("Approved")) + offers, {}};
	if (std::string langs = get("new_languages"); !langs.empty()) {
		row.status += " \u00b7 " + std::vformat(_("shown untranslated in {}"), std::make_format_args(langs));
		row.buttons.push_back({_("Review Translations…"), false});
	}
	row.buttons.push_back({_("Refuse"), true});
	return row;
}

/* Stop all: what the stop key does (the hub asks the compositor). */
/* The properties the page shows (the others, calls coming and going, ask
 * for nothing to be redrawn). */
constexpr std::string_view kShown[] = {"Agents", "Bindings", "Grants", "Providers", "Mutes", "WindowMutes"};

void show_stopped(Page *p);

void hub_changed(Page *p, GVariant *changed, const char *const *invalidated) {
	bool shown = false;
	GVariantIter it;
	const char *name = nullptr;
	g_variant_iter_init(&it, changed);
	while (g_variant_iter_next(&it, "{&sv}", &name, nullptr))
		shown = shown || std::ranges::find(kShown, std::string_view(name)) != std::end(kShown);
	for (size_t i = 0; invalidated != nullptr && invalidated[i] != nullptr; ++i)
		shown = shown || std::ranges::find(kShown, std::string_view(invalidated[i])) != std::end(kShown);
	if (shown)
		refresh(p);
	show_stopped(p);
}

bool hub_stopped(Page *p) {
	wb::GVariantPtr v{p->hub ? g_dbus_proxy_get_cached_property(p->hub.get(), "Stopped") : nullptr};
	return v && g_variant_is_of_type(v.get(), G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v.get());
}

/* Stopped, once the hub says so (its Stopped), not before. */
void show_stopped(Page *p) {
	if (p->stopping && hub_stopped(p)) {
		p->stopping = false;
		set_status(p, _("Assistants stopped: resume them at Waybox's indicator."));
	}
}

void stop_all(Page *p) {
	if (!p->hub)
		return;
	p->stopping = true;
	set_status(p, _("Stopping assistants…"));
	hub_call(p, "Stop", nullptr, [](Page *p, GError *err) {
		if (err != nullptr) {
			p->stopping = false;
			set_status(p, wb::printf_string(_("Not stopped: %s"), reason(err).c_str()), true);
			return;
		}
		show_stopped(p);
	});
}

void revoke(Page *p, const std::string &id) {
	if (!p->hub)
		return;
	set_status(p, _("Revoking…"));
	hub_call(p, "Revoke", g_variant_new("(s)", id.c_str()), [id](Page *p, GError *err) {
		/* (refused: the assistant's set-up kept, for its token still works) */
		if (err != nullptr && !not_saved(err)) {
			set_status(p, wb::printf_string(_("Not revoked: %s"), reason(err).c_str()), true);
			return;
		}
		if (auto it = p->added_for.find(id); it != p->added_for.end()) {
			if (const wb::AgentClient *c = client_of(p, it->second))
				unconfigure(*c);
			save_added(p, id, "");
		}
		set_status(p, err != nullptr ? reason(err, true) : _("Revoked: its token no longer works."),
				err != nullptr);
	});
}

GtkWidget *row_label(const std::string &text, bool dim = false) {
	GtkWidget *l = gtk_label_new(text.c_str());
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
	if (dim)
		gtk_widget_add_css_class(l, "dim-label");
	return l;
}

void clear(GtkWidget *box) {
	while (GtkWidget *c = gtk_widget_get_first_child(box)) {
		if (GTK_IS_LIST_BOX(box))
			gtk_list_box_remove(GTK_LIST_BOX(box), c);
		else
			gtk_box_remove(GTK_BOX(box), c);
	}
}

/* The tools a connected assistant isn't listed, which it reaches by
 * searching (left to the gateway: its profile's List=, MaxListedTools):
 * "3 tools through search", or "" for none. */
std::string through_search(const Record &a) {
	auto left = a.contains("through_gateway") ? wb::parse_number<int64_t>(a.at("through_gateway")) : std::nullopt;
	if (!left || *left <= 0)
		return {};
	return wb::printf_string(ngettext("%lld tool through search", "%lld tools through search",
			static_cast<unsigned long>(*left)), static_cast<long long>(*left));
}

/* A connected assistant as its row names it: the user's label, and what
 * the agent calls itself when that says more (not the same words twice);
 * when it connected, so two alike are told apart ("since 08:32"). */
std::string connected_name(const Record &a) {
	std::string label = a.contains("label") && !a.at("label").empty() ? a.at("label") : _("(unnamed)");
	std::string client = a.contains("client") ? a.at("client") : "";
	std::string name = client.empty() || client == label ? label : label + " \u00b7 " + client;
	if (auto since = a.contains("since") ? wb::parse_number<int64_t>(a.at("since")) : std::nullopt;
			since && *since > 0) {
		wb::GDateTimePtr t(g_date_time_new_from_unix_local(*since));
		if (t) {
			wb::GCharPtr hm(g_date_time_format(t.get(), "%H:%M"));
			name += wb::printf_string(_("  (since %s)"), hm.get());
		}
	}
	return name;
}

/* A shared window as its row names it: the assistant (its binding's label,
 * or the connected one's), the window by its app id (its own word), since
 * when. */
std::string shared_name(Page *p, const Record &w) {
	std::string who;
	if (w.contains("binding"))
		for (const Record &b : p->bindings)
			if (b.contains("id") && b.at("id") == w.at("binding"))
				who = b.contains("label") ? b.at("label") : "";
	if (w.contains("agent"))
		for (const Record &a : p->agents)
			if (a.contains("id") && a.at("id") == w.at("agent"))
				who = a.contains("label") && !a.at("label").empty() ? a.at("label") : _("(unnamed)");
	if (who.empty())
		who = w.contains("ask") ? w.at("ask") : _("An assistant");
	std::string app = w.contains("app_id") && !w.at("app_id").empty() ? w.at("app_id") : _("a window");
	std::string name = who + ": " + app;
	if (auto since = w.contains("since") ? wb::parse_number<int64_t>(w.at("since")) : std::nullopt;
			since && *since > 0) {
		wb::GDateTimePtr t(g_date_time_new_from_unix_local(*since));
		if (t) {
			wb::GCharPtr hm(g_date_time_format(t.get(), "%H:%M"));
			name += wb::printf_string(_("  (since %s)"), hm.get());
		}
	}
	return name;
}

void toggle_provider(Page *p, const std::string &id, GtkWidget *fold, GtkWidget *revealer);

/* A provider's icon: its manifest's (a theme's name, or a path), else the
 * app's whose id is its Id, else a generic one. (Its own claim: the row
 * shows its Id beside it.) */
GtkWidget *provider_icon(const Record &r) {
	std::string icon = r.contains("icon") ? r.at("icon") : "";
	std::string id = r.contains("id") ? r.at("id") : "";
	GtkWidget *image = nullptr;
	if (icon.starts_with("/")) {
		image = gtk_image_new_from_file(icon.c_str());
	} else if (!icon.empty()) {
		image = gtk_image_new_from_icon_name(icon.c_str());
	} else if (wb::GObjectPtr<GDesktopAppInfo> app{g_desktop_app_info_new((id + ".desktop").c_str())};
			app && g_app_info_get_icon(G_APP_INFO(app.get())) != nullptr) {
		image = gtk_image_new_from_gicon(g_app_info_get_icon(G_APP_INFO(app.get())));
	} else {
		image = gtk_image_new_from_icon_name(id == "desktop" ? "video-display" : "application-x-addon");
	}
	gtk_image_set_pixel_size(GTK_IMAGE(image), 32);
	gtk_widget_set_valign(image, GTK_ALIGN_START);
	return image;
}

/* A sensitivity, as a badge: the riskier, the louder (the theme's colors). */
GtkWidget *sensitivity_badge(const std::string &s) {
	GtkWidget *badge = gtk_label_new(s.c_str());
	gtk_widget_add_css_class(badge, "wb-badge");
	if (s == "act")
		gtk_widget_add_css_class(badge, "warning");
	else if (s == "destroy" || s == "capture" || s == "input" || s == "exec")
		gtk_widget_add_css_class(badge, "error");
	else
		gtk_widget_add_css_class(badge, "dim-label");
	gtk_widget_set_valign(badge, GTK_ALIGN_START);  /* (beside the tool's name, not its description) */
	return badge;
}

/* The tools a provider claims, from ProviderDetails: a row each (its
 * sensitivity, title or name, description). */
void fill_tools(GtkWidget *box, GVariant *details) {
	clear(box);
	wb::GVariantPtr tools{g_variant_lookup_value(details, "tools", G_VARIANT_TYPE("aa{sv}"))};
	if (!tools || g_variant_n_children(tools.get()) == 0) {
		gtk_box_append(GTK_BOX(box), row_label(_("No tools."), true));
		return;
	}
	for (const Record &t : records(tools.get())) {
		auto get = [&](const char *k) { return t.contains(k) ? t.at(k) : std::string(); };
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *badge = sensitivity_badge(get("sensitivity"));
		gtk_widget_set_size_request(badge, 64, -1);
		gtk_box_append(GTK_BOX(row), badge);
		GtkWidget *texts = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		std::string title = get("title").empty() ? get("name") : get("title");
		GtkWidget *name = row_label(title + (get("title").empty() ? "" : "  (" + get("name") + ")"));
		gtk_box_append(GTK_BOX(texts), name);
		if (!get("description").empty()) {
			GtkWidget *d = row_label(get("description"), true);
			gtk_label_set_wrap(GTK_LABEL(d), TRUE);
			gtk_label_set_ellipsize(GTK_LABEL(d), PANGO_ELLIPSIZE_NONE);
			gtk_box_append(GTK_BOX(texts), d);
		}
		gtk_widget_set_hexpand(texts, TRUE);
		gtk_box_append(GTK_BOX(row), texts);
		gtk_box_append(GTK_BOX(box), row);
	}
}

void load_tools(Page *p, const std::string &id) {
	if (!p->hub)
		return;
	struct Ctx {
		Page *p;
		std::string id;
	};
	g_dbus_proxy_call(p->hub.get(), "ProviderDetails", g_variant_new("(s)", id.c_str()),
			G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<Ctx> c(static_cast<Ctx *>(d));
		wb::GVariantPtr r{g_dbus_proxy_call_finish(G_DBUS_PROXY(src), res, nullptr)};
		if (current != c->p || !r)
			return;  /* (the page gone, or the hub) */
		wb::GVariantPtr details{g_variant_get_child_value(r.get(), 0)};
		c->p->tools_of[c->id] = wb::GVariantPtr{g_variant_ref(details.get())};
		if (auto it = c->p->tools_boxes.find(c->id); it != c->p->tools_boxes.end())
			fill_tools(it->second, details.get());
	}, new Ctx{p, id});
}

/* A provider's row: unfold arrow, icon, name and Id, what it is now, what
 * can be done; unfolded, the tools it claims. */
GtkWidget *provider_widget(Page *p, const Record &r) {
	std::string id = r.contains("id") ? r.at("id") : "";
	ProviderRow pr = provider_row(r);
	GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	bool open = p->open_providers.contains(id);
	GtkWidget *fold = gtk_button_new_from_icon_name(open ? "pan-down-symbolic" : "pan-end-symbolic");
	gtk_widget_add_css_class(fold, "flat");
	gtk_widget_set_valign(fold, GTK_ALIGN_START);
	gtk_widget_set_tooltip_text(fold, _("The tools it says it has"));
	gtk_box_append(GTK_BOX(row), fold);
	gtk_box_append(GTK_BOX(row), provider_icon(r));
	GtkWidget *texts = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand(texts, TRUE);
	GtkWidget *title = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(title), row_label(r.contains("name") ? r.at("name") : id));
	gtk_box_append(GTK_BOX(title), row_label(id, true));
	gtk_box_append(GTK_BOX(texts), title);
	GtkWidget *status = row_label(pr.status, true);
	gtk_label_set_wrap(GTK_LABEL(status), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(status), PANGO_ELLIPSIZE_NONE);
	gtk_box_append(GTK_BOX(texts), status);
	gtk_box_append(GTK_BOX(row), texts);
	for (const auto &[label, refuse] : pr.buttons) {
		GtkWidget *button = gtk_button_new_with_label(label.c_str());
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		if (!refuse)
			gtk_widget_add_css_class(button, "suggested-action");
		gtk_widget_set_tooltip_text(button, refuse ? _("Its tools are offered to no assistant until you approve it again")
				: _("Waybox shows its program and its tools as assistants read them, to approve"));
		g_object_set_data_full(G_OBJECT(button), "wb-id", g_strdup(id.c_str()), g_free);
		g_signal_connect(button, "clicked", refuse
				? G_CALLBACK(+[](GtkButton *b, gpointer data) {
					refuse_provider(static_cast<Page *>(data),
							static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")));
				})
				: G_CALLBACK(+[](GtkButton *b, gpointer data) {
					review_provider(static_cast<Page *>(data),
							static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")));
				}), p);
		gtk_box_append(GTK_BOX(row), button);
	}
	gtk_box_append(GTK_BOX(outer), row);
	GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_add_css_class(tools, "wb-tools");
	GtkWidget *revealer = gtk_revealer_new();
	gtk_revealer_set_child(GTK_REVEALER(revealer), tools);
	gtk_revealer_set_reveal_child(GTK_REVEALER(revealer), open);
	gtk_box_append(GTK_BOX(outer), revealer);
	p->tools_boxes[id] = tools;
	if (auto it = p->tools_of.find(id); it != p->tools_of.end())
		fill_tools(tools, it->second.get());
	else
		gtk_box_append(GTK_BOX(tools), row_label(_("Loading…"), true));
	if (open && !p->tools_of.contains(id))
		load_tools(p, id);
	g_object_set_data_full(G_OBJECT(fold), "wb-id", g_strdup(id.c_str()), g_free);
	g_object_set_data(G_OBJECT(fold), "wb-revealer", revealer);
	g_signal_connect(fold, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
		toggle_provider(static_cast<Page *>(data), static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")),
				GTK_WIDGET(b), static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(b), "wb-revealer")));
	}), p);
	return outer;
}

/* Unfolded (its tools asked for, the first time) or folded again. */
void toggle_provider(Page *p, const std::string &id, GtkWidget *fold, GtkWidget *revealer) {
	bool open = !p->open_providers.contains(id);
	if (open)
		p->open_providers.insert(id);
	else
		p->open_providers.erase(id);
	if (fold != nullptr)
		gtk_button_set_icon_name(GTK_BUTTON(fold), open ? "pan-down-symbolic" : "pan-end-symbolic");
	if (revealer != nullptr)
		gtk_revealer_set_reveal_child(GTK_REVEALER(revealer), open);
	if (open && !p->tools_of.contains(id))
		load_tools(p, id);
}

/* waybox-dbus-tools: where it's installed, or where a test says. */
std::string dbus_tools() {
	const char *env = getenv("WAYBOX_DBUS_TOOLS");
	return env != nullptr && *env ? env : WB_DBUS_TOOLS;
}

std::string dbus_ini() {
	return config_dir() + "/dbus.ini";
}

/* The interfaces turned on (dbus.ini's [Interface NAME] sections). */
std::vector<std::string> dbus_turned_on() {
	std::vector<std::string> out;
	auto doc = wb::ini::Document::parse(wb::read_regular_file(dbus_ini(), 1 << 20).value_or(""));
	for (const std::string &sec : doc.sections())
		if (sec.starts_with("Interface "))
			out.push_back(sec.substr(10));
	return out;
}

/* A bus name as a row shows it: past its interface-like prefix
 * ("org.mpris.MediaPlayer2.vlc" → "vlc"). */
std::string short_service(const std::string &service) {
	size_t dot = service.rfind('.');
	return dot == std::string::npos ? service : service.substr(dot + 1);
}

void fill_dbus(Page *p);

/* Turned on or off: dbus.ini, then the manifest written anew, then its
 * card asked for (the user's own act: Waybox shows every tool). False if
 * dbus.ini couldn't be changed: nothing is. */
bool dbus_turn(Page *p, const std::string &interface, bool on) {
	std::string why = edit_ini(dbus_ini(), [&](wb::ini::Document &doc) {
		std::string section = "Interface " + interface;
		if (on)
			doc.set(section, "Enabled", "true");
		else
			doc.remove_section(section);
	});
	if (!why.empty()) {
		set_status(p, wb::printf_string(_("Not saved: %s"), why.c_str()), true);
		return false;
	}
	const char *argv[] = {nullptr, "--write-manifest", nullptr};
	std::string exe = dbus_tools();
	argv[0] = exe.c_str();
	wb::GErrorPtr err;
	wb::GObjectPtr<GSubprocess> proc(g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_SILENCE, wb::out_ptr(err)));
	if (!proc) {
		set_status(p, std::string(_("The interfaces' tools couldn't be written: ")) + err->message, true);
		return true;
	}
	g_subprocess_wait_async(proc.get(), nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
		auto *p = static_cast<Page *>(d);
		g_subprocess_wait_finish(G_SUBPROCESS(src), res, nullptr);
		if (current != p)
			return;
		fill_dbus(p);  /* (not before: the switch is still in use, and goes) */
		std::string manifest = std::string(g_get_user_data_dir()) + "/agents/tools/org.waybox.DBus.ini";
		if (g_file_test(manifest.c_str(), G_FILE_TEST_EXISTS))
			review_provider(p, "org.waybox.DBus");
		else
			set_status(p, _("No interface turned on has a program providing it now: no tools."));
	}, p);
	return true;
}

void dbus_scan(Page *p) {
	if (p->scanning)
		return;
	p->scanning = true;
	gtk_button_set_label(GTK_BUTTON(p->dbus_scan), _("Looking…"));
	gtk_widget_set_sensitive(p->dbus_scan, FALSE);
	std::string exe = dbus_tools();
	const char *argv[] = {exe.c_str(), "--list-interfaces", nullptr};
	wb::GErrorPtr err;
	wb::GObjectPtr<GSubprocess> proc(g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE, wb::out_ptr(err)));
	if (!proc) {
		p->scanning = false;
		gtk_button_set_label(GTK_BUTTON(p->dbus_scan), _("Look on the Bus"));
		gtk_widget_set_sensitive(p->dbus_scan, TRUE);
		set_status(p, std::string(_("The bus couldn't be looked at: ")) + err->message, true);
		return;
	}
	g_subprocess_communicate_utf8_async(proc.get(), nullptr, nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
		auto *p = static_cast<Page *>(d);
		char *out = nullptr;
		g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, nullptr, nullptr);
		wb::GCharPtr held(out);
		if (current != p)
			return;
		p->scanning = false;
		p->scanned = true;
		gtk_button_set_label(GTK_BUTTON(p->dbus_scan), _("Look Again"));
		gtk_widget_set_sensitive(p->dbus_scan, TRUE);
		p->interfaces.clear();
		if (auto j = out != nullptr ? wb::json::parse(out) : std::nullopt)
			if (const wb::json::Value *list = j->get("interfaces"); list && list->array())
				for (const wb::json::Value &i : *list->array()) {
					Page::Interface x{i.str("name"), {}, 0, 0};
					if (const wb::json::Value *s = i.get("services"); s && s->array())
						for (const wb::json::Value &v : *s->array())
							if (v.string())
								x.services.push_back(*v.string());
					if (const wb::json::Value *m = i.get("methods"); m && m->number())
						x.methods = static_cast<int>(*m->number());
					if (const wb::json::Value *m = i.get("properties"); m && m->number())
						x.properties = static_cast<int>(*m->number());
					p->interfaces.push_back(std::move(x));
				}
		fill_dbus(p);
	}, p);
}

/* The list: those turned on first (whether running or not), then the
 * others found, each with its switch. */
void fill_dbus(Page *p) {
	clear(p->dbus_box);
	p->dbus_switches.clear();
	std::vector<std::string> on = dbus_turned_on();
	std::vector<Page::Interface> rows;
	for (const std::string &name : on) {
		auto it = std::ranges::find(p->interfaces, name, &Page::Interface::name);
		rows.push_back(it != p->interfaces.end() ? *it : Page::Interface{name, {}, -1, -1});
	}
	for (const Page::Interface &i : p->interfaces)
		if (std::ranges::find(on, i.name) == on.end())
			rows.push_back(i);
	for (const Page::Interface &i : rows) {
		bool is_on = std::ranges::find(on, i.name) != on.end();
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *texts = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
		gtk_widget_set_hexpand(texts, TRUE);
		gtk_box_append(GTK_BOX(texts), row_label(i.name));
		std::string by;
		for (const std::string &s : i.services)
			by += (by.empty() ? "" : ", ") + short_service(s);
		std::string what = i.methods < 0 ? std::string(_("No program provides it now"))
				: wb::printf_string(_("%d methods, %d properties · by %s"), i.methods, i.properties, by.c_str());
		gtk_box_append(GTK_BOX(texts), row_label(what, true));
		gtk_box_append(GTK_BOX(row), texts);
		GtkWidget *sw = gtk_switch_new();
		gtk_switch_set_active(GTK_SWITCH(sw), is_on);
		gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
		g_object_set_data_full(G_OBJECT(sw), "wb-iface", g_strdup(i.name.c_str()), g_free);
		g_signal_connect(sw, "state-set", G_CALLBACK(+[](GtkSwitch *s, gboolean state, gpointer d) -> gboolean {
			auto *page = static_cast<Page *>(d);
			if (page->updating || dbus_turn(page,
					static_cast<const char *>(g_object_get_data(G_OBJECT(s), "wb-iface")), state))
				return FALSE;
			page->updating = true;
			gtk_switch_set_active(s, !state);
			page->updating = false;
			return TRUE;
		}), p);
		name_control(sw, i.name.c_str());
		gtk_box_append(GTK_BOX(row), sw);
		gtk_list_box_append(GTK_LIST_BOX(p->dbus_box), row);
		p->dbus_switches[i.name] = GTK_SWITCH(sw);
	}
	if (rows.empty()) {
		GtkWidget *none = row_label(p->scanned ? _("No interfaces found.")
				: _("Look on the bus to list the interfaces programs publish."), true);
		gtk_widget_set_margin_top(none, 6);
		gtk_widget_set_margin_bottom(none, 6);
		gtk_list_box_append(GTK_LIST_BOX(p->dbus_box), none);
	}
}

void refresh(Page *p);

/* The connected agents' rows, each with its Bind form. */
void fill_connected(Page *p) {
	if (p->bind_open != nullptr) {
		p->connected_stale = true;
		return;
	}
	p->connected_stale = false;
	++p->connected_fills;
	p->bind_forms.clear();
	p->muted_rows.clear();
	clear(p->connected);
	for (const Record &a : p->agents) {
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *name = row_label(connected_name(a));
		gtk_widget_set_hexpand(name, TRUE);
		gtk_box_append(GTK_BOX(row), name);
		gtk_box_append(GTK_BOX(row), row_label(a.contains("profile") ? a.at("profile") : "", true));
		/* Tools it isn't listed (left to the gateway: its profile's List=,
		 * MaxListedTools), which it reaches by searching. */
		if (std::string searched = through_search(a); !searched.empty()) {
			GtkWidget *more = row_label(searched, true);
			gtk_widget_set_tooltip_text(more, wb::printf_string(_("Listed %s tools; it finds the rest with "
					"tools__search and calls them with tools__call, at the same levels. A profile's List= "
					"and MaxListedTools in settings.ini decide what's listed."),
					a.contains("listed") ? a.at("listed").c_str() : "?").c_str());
			gtk_box_append(GTK_BOX(row), more);
		}
		GtkWidget *bind = gtk_menu_button_new();
		gtk_menu_button_set_label(GTK_MENU_BUTTON(bind), _("Bind…"));
		gtk_widget_set_tooltip_text(bind, _("Give it a name and a profile of its own (Waybox asks you to confirm)"));
		GtkWidget *pop = gtk_popover_new();
		GtkWidget *form = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
		GtkWidget *name_entry = gtk_entry_new();
		gtk_editable_set_text(GTK_EDITABLE(name_entry),
				a.contains("label") && !a.at("label").empty() ? a.at("label").c_str() : "");
		gtk_entry_set_placeholder_text(GTK_ENTRY(name_entry), _("Name"));
		name_control(name_entry, _("Name"));
		GtkWidget *prof = gtk_drop_down_new_from_strings(kProfileStrings);
		name_control(prof, _("Profile"));
		GtkWidget *go = gtk_button_new_with_label(_("Bind…"));
		gtk_widget_add_css_class(go, "suggested-action");
		g_object_set_data_full(G_OBJECT(go), "wb-id", g_strdup(a.contains("id") ? a.at("id").c_str() : ""), g_free);
		g_object_set_data(G_OBJECT(go), "wb-name", name_entry);
		g_object_set_data(G_OBJECT(go), "wb-profile", prof);
		g_object_set_data(G_OBJECT(go), "wb-popover", pop);
		g_signal_connect(go, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
			auto *page = static_cast<Page *>(data);
			auto *entry = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(b), "wb-name"));
			auto *drop = static_cast<GtkDropDown *>(g_object_get_data(G_OBJECT(b), "wb-profile"));
			guint i = gtk_drop_down_get_selected(drop);
			bind_connected(page, static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")),
					gtk_editable_get_text(GTK_EDITABLE(entry)), i < std::size(kProfiles) ? kProfiles[i] : "safe");
			gtk_popover_popdown(GTK_POPOVER(g_object_get_data(G_OBJECT(b), "wb-popover")));
		}), p);
		gtk_box_append(GTK_BOX(form), name_entry);
		gtk_box_append(GTK_BOX(form), prof);
		gtk_box_append(GTK_BOX(form), go);
		gtk_popover_set_child(GTK_POPOVER(pop), form);
		gtk_menu_button_set_popover(GTK_MENU_BUTTON(bind), pop);
		g_signal_connect(pop, "show", G_CALLBACK(+[](GtkWidget *w, gpointer d) {
			static_cast<Page *>(d)->bind_open = w;
		}), p);
		/* (closed: what changed meanwhile shown, once it's done closing) */
		g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *, gpointer d) {
			auto *page = static_cast<Page *>(d);
			page->bind_open = nullptr;
			if (page->connected_stale)
				g_idle_add(+[](gpointer d) -> gboolean {
					if (current == static_cast<Page *>(d) && current->bind_open == nullptr)
						fill_connected(current);
					return G_SOURCE_REMOVE;
				}, page);
		}), p);
		if (a.contains("id"))
			p->bind_forms[a.at("id")] = {bind, name_entry};
		gtk_box_append(GTK_BOX(row), bind);
		/* Its windows: muted (until when, Unmute), or a way to mute them. */
		std::string key = a.contains("mute_key") ? a.at("mute_key") : "";
		if (a.contains("windows_muted")) {
			p->muted_rows.push_back(a.contains("id") ? a.at("id") : "");
			gtk_box_append(GTK_BOX(row), row_label(std::string(_("windows muted")) + " " +
					until_text(a, "windows_muted"), true));
			gtk_box_append(GTK_BOX(row), unmute_windows_button(p, key));
		} else if (!key.empty()) {
			GtkWidget *mute = gtk_menu_button_new();
			gtk_menu_button_set_label(GTK_MENU_BUTTON(mute), _("Mute Windows…"));
			gtk_widget_set_tooltip_text(mute, _("Its questions, forms, output and notices aren't shown meanwhile; "
					"it's told you muted them"));
			GtkWidget *mpop = gtk_popover_new();
			GtkWidget *choices = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
			/* (unbound: nothing names it but this connection) */
			if (key.starts_with("connection:")) {
				GtkWidget *note = row_label(_("Only while this connection lasts: bind it to keep "
						"the mute when it connects again."), true);
				gtk_label_set_wrap(GTK_LABEL(note), TRUE);
				gtk_label_set_max_width_chars(GTK_LABEL(note), 32);
				gtk_label_set_ellipsize(GTK_LABEL(note), PANGO_ELLIPSIZE_NONE);
				gtk_box_append(GTK_BOX(choices), note);
			}
			struct Choice {
				const char *label;
				int64_t seconds;  /* (-1: until tomorrow) */
			};
			for (const Choice &c : {Choice{_("For 5 Minutes"), 300}, Choice{_("For an Hour"), 3600},
					Choice{_("Until Tomorrow"), -1}}) {
				GtkWidget *b = gtk_button_new_with_label(c.label);
				gtk_widget_add_css_class(b, "flat");
				g_object_set_data_full(G_OBJECT(b), "wb-id", g_strdup(a.contains("id") ? a.at("id").c_str() : ""), g_free);
				g_object_set_data(G_OBJECT(b), "wb-seconds", GINT_TO_POINTER(static_cast<int>(c.seconds)));
				g_object_set_data(G_OBJECT(b), "wb-popover", mpop);
				g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
					int s = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "wb-seconds"));
					mute_windows(static_cast<Page *>(data), static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")),
							s < 0 ? until_tomorrow() : s);
					gtk_popover_popdown(GTK_POPOVER(g_object_get_data(G_OBJECT(b), "wb-popover")));
				}), p);
				gtk_box_append(GTK_BOX(choices), b);
			}
			gtk_popover_set_child(GTK_POPOVER(mpop), choices);
			gtk_menu_button_set_popover(GTK_MENU_BUTTON(mute), mpop);
			gtk_box_append(GTK_BOX(row), mute);
		}
		gtk_box_append(GTK_BOX(p->connected), row);
	}
	if (p->agents.empty())
		gtk_box_append(GTK_BOX(p->connected), row_label(_("None connected now."), true));
}

/* Agent UI's kinds as the page names them. */
const char *ui_kind_label(const std::string &kind) {
	if (kind == "ask")
		return _("Questions");
	if (kind == "choose")
		return _("Choices");
	if (kind == "form")
		return _("Forms");
	if (kind == "output")
		return _("Output");
	if (kind == "progress")
		return _("Progress");
	if (kind == "notify")
		return _("Notices");
	return _("Choosing a file");
}

constexpr const char *kUiBuiltin = "org.waybox.AgentUI";

/* What [Agent UI] says for a kind now, as the hub reads it (the least
 * preferred file first, each over the last): "", "off" or the provider
 * tried first. */
std::string ui_value(const std::string &kind) {
	wb::agent::UiChoice c;
	std::vector<std::string> notes;
	for (const std::string &path : wb::agent_settings_files().by_preference() | std::views::reverse)
		c.apply(wb::read_regular_file(path, 1 << 20).value_or(""), notes);
	auto it = c.kinds.find(kind);
	if (it == c.kinds.end())
		return "";
	return it->second.off ? "off" : it->second.first.empty() ? "" : it->second.first.front();
}

/* The settings.ini this page writes, the user's. "" when the system's say
 * it doesn't count: then the page is shown so, and nothing is written. */
std::string settings_to_write(Page *p) {
	std::string path = wb::agent_settings_files().user;
	if (path.empty())
		refresh(p);
	return path;
}

/* A change that wasn't made: the controls show what's in force, and why. */
void not_changed(Page *p, const std::string &why) {
	refresh(p);
	set_status(p, wb::printf_string(_("Not saved: %s"), why.c_str()), true);
}

void set_ui_choice(Page *p, const std::string &kind, const std::string &value) {
	std::string path = settings_to_write(p);
	if (path.empty())
		return;
	auto set = [&](wb::ini::Document &doc) { doc.set("Agent UI", kind, value); };
	/* (automatic: the user's line gone; "" only over a distribution's choice) */
	std::string why = value.empty() ? edit_ini(path, [&](wb::ini::Document &doc) {
		doc.remove("Agent UI", kind);
	}) : edit_ini(path, set);
	if (why.empty() && value.empty() && !ui_value(kind).empty())
		why = edit_ini(path, set);
	if (!why.empty()) {
		not_changed(p, why);
		return;
	}
	/* (the hub reads it as it changes) */
	std::string what = ui_kind_label(kind);
	set_status(p, value == "off" ? std::vformat(_("{}: off. Assistants asking are told so."), std::make_format_args(what))
			: std::vformat(_("{}: saved."), std::make_format_args(what)));
}

/* A dropdown per kind: automatic, the installed programs that show it,
 * Waybox's window, off (notices and choosing a file: on or off). */
void fill_ui_choice(Page *p) {
	for (const std::string &kind : wb::agent::ui_choice_kinds()) {
		std::vector<std::string> values{""}, labels;
		if (kind == "notify")
			labels.push_back(_("Your notification daemon"));
		else if (kind == "pick_file")
			labels.push_back(_("The desktop's file chooser"));
		else
			labels.push_back(_("Automatic"));
		std::string now = ui_value(kind);
		if (wb::agent::ui_choice_by_provider(kind)) {
			for (const Record &r : p->providers) {
				std::string id = r.contains("id") ? r.at("id") : "";
				if (!r.contains("kinds") || r.contains("builtin") || (r.contains("state") && r.at("state") != "approved"))
					continue;
				std::string kinds = ", " + r.at("kinds") + ",";
				if (kinds.find(", " + kind + ",") == std::string::npos)
					continue;
				values.push_back(id);
				labels.push_back(r.contains("name") && !r.at("name").empty() ? r.at("name") : id);
			}
			values.emplace_back(kUiBuiltin);
			labels.push_back(_("Waybox's window"));
			/* (one chosen that isn't there now: kept, said so) */
			if (now != "off" && std::ranges::find(values, now) == values.end()) {
				values.push_back(now);
				labels.push_back(std::vformat(_("{} (not installed)"), std::make_format_args(now)));
			}
		}
		values.emplace_back("off");
		labels.push_back(_("Off"));
		GtkDropDown *drop = p->ui_drops[kind];
		guint at = static_cast<guint>(std::ranges::find(values, now) - values.begin());
		p->updating = true;
		if (p->ui_values[kind] != values) {
			std::vector<const char *> strs;
			for (const std::string &l : labels)
				strs.push_back(l.c_str());
			strs.push_back(nullptr);
			gtk_drop_down_set_model(drop, G_LIST_MODEL(gtk_string_list_new(strs.data())));
			p->ui_values[kind] = std::move(values);
		}
		gtk_drop_down_set_selected(drop, at < p->ui_values[kind].size() ? at : 0);
		p->updating = false;
	}
}

/* What a bound one may do, as its row says it: its profile, or that it
 * offers tools (a sandboxed app: it uses none, so it has no profile). */
std::string bound_as(const Record &b) {
	if (b.contains("role") && b.at("role") == "provider")
		return _("offers tools");
	return b.contains("profile") ? b.at("profile") : "";
}

void fill_lists(Page *p) {
	fill_connected(p);
	fill_ui_choice(p);
	clear(p->bound);
	for (const Record &b : p->bindings) {
		std::string id = b.contains("id") ? b.at("id") : "";
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *name = row_label(b.contains("label") ? b.at("label") : id);
		gtk_widget_set_hexpand(name, TRUE);
		gtk_box_append(GTK_BOX(row), name);
		const bool app = b.contains("app_id") && !b.at("app_id").empty();
		gtk_box_append(GTK_BOX(row), row_label(bound_as(b), true));
		if (auto it = p->added_for.find(id); it != p->added_for.end())
			if (const wb::AgentClient *c = client_of(p, it->second))
				gtk_box_append(GTK_BOX(row), row_label(c->name, true));
		GtkWidget *button = gtk_button_new_with_label(_("Revoke"));
		gtk_widget_set_tooltip_text(button, app ? _("It's disconnected at once, and asks again next time")
				: _("Its token stops working at once"));
		g_object_set_data_full(G_OBJECT(button), "wb-id", g_strdup(id.c_str()), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
			revoke(static_cast<Page *>(data),
					static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")));
		}), p);
		gtk_box_append(GTK_BOX(row), button);
		gtk_box_append(GTK_BOX(p->bound), row);
	}
	if (p->bindings.empty())
		gtk_box_append(GTK_BOX(p->bound), row_label(_("None bound yet."), true));
	clear(p->shared_box);
	for (const Record &w : p->shared) {
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *name = row_label(shared_name(p, w));
		gtk_widget_set_hexpand(name, TRUE);
		gtk_box_append(GTK_BOX(row), name);
		GtkWidget *button = gtk_button_new_with_label(_("Stop Sharing"));
		gtk_widget_set_tooltip_text(button, _("The assistant can't see this window any more"));
		g_object_set_data_full(G_OBJECT(button), "wb-id",
				g_strdup(w.contains("id") ? w.at("id").c_str() : ""), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
			revoke(static_cast<Page *>(data),
					static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-id")));
		}), p);
		gtk_box_append(GTK_BOX(row), button);
		gtk_box_append(GTK_BOX(p->shared_box), row);
	}
	/* (only while there's one: most of the time, nothing to say) */
	gtk_widget_set_visible(p->shared_heading, !p->shared.empty());
	gtk_widget_set_visible(p->shared_box, !p->shared.empty());
	clear(p->mutes_box);
	for (const Record &m : p->mutes) {
		std::string key = m.contains("key") ? m.at("key") : "";
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *name = row_label(mute_name(m));
		gtk_widget_set_hexpand(name, TRUE);
		gtk_box_append(GTK_BOX(row), name);
		GtkWidget *button = gtk_button_new_with_label(_("Unmute"));
		gtk_widget_set_tooltip_text(button, _("It may ask you again"));
		g_object_set_data_full(G_OBJECT(button), "wb-key", g_strdup(key.c_str()), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer data) {
			unmute(static_cast<Page *>(data), static_cast<const char *>(g_object_get_data(G_OBJECT(b), "wb-key")));
		}), p);
		gtk_box_append(GTK_BOX(row), button);
		gtk_box_append(GTK_BOX(p->mutes_box), row);
	}
	/* (only while there's one) */
	gtk_widget_set_visible(p->mutes_heading, !p->mutes.empty());
	gtk_widget_set_visible(p->mutes_box, !p->mutes.empty());
	clear(p->window_mutes_box);
	for (const Record &m : p->window_mutes) {
		std::string key = m.contains("key") ? m.at("key") : "";
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		std::string text = (m.contains("label") && !m.at("label").empty() ? m.at("label") : key) + "  (" +
				until_text(m, "until") + ")";
		if (key.starts_with("connection:"))
			text += std::string("  · ") + _("this connection only");
		GtkWidget *name = row_label(text);
		gtk_widget_set_hexpand(name, TRUE);
		gtk_box_append(GTK_BOX(row), name);
		gtk_box_append(GTK_BOX(row), unmute_windows_button(p, key));
		gtk_box_append(GTK_BOX(p->window_mutes_box), row);
	}
	gtk_widget_set_visible(p->window_mutes_heading, !p->window_mutes.empty());
	gtk_widget_set_visible(p->window_mutes_box, !p->window_mutes.empty());
	clear(p->providers_box);
	p->tools_boxes.clear();
	for (const Record &r : p->providers)
		gtk_list_box_append(GTK_LIST_BOX(p->providers_box), provider_widget(p, r));
	if (p->providers.empty()) {
		GtkWidget *none = row_label(_("None installed."), true);
		gtk_widget_set_margin_top(none, 6);
		gtk_widget_set_margin_bottom(none, 6);
		gtk_list_box_append(GTK_LIST_BOX(p->providers_box), none);
	}
}

void refresh(Page *p) {
	bool running = p->hub && wb::GCharPtr(g_dbus_proxy_get_name_owner(p->hub.get())) != nullptr;
	/* The system's settings alone: what's written to the user's is shown,
	 * not changed. */
	const std::string managed = wb::agent_settings_files().ignored;
	gtk_label_set_text(GTK_LABEL(p->managed_why), managed.c_str());
	gtk_widget_set_visible(p->managed, !managed.empty());
	gtk_widget_set_sensitive(GTK_WIDGET(p->enabled), managed.empty());
	gtk_widget_set_sensitive(p->ui_grid, managed.empty());
	p->updating = true;
	gtk_switch_set_active(p->enabled, tools_enabled());
	p->updating = false;
	gtk_label_set_text(GTK_LABEL(p->enabled_word),
			gtk_switch_get_active(p->enabled) ? _("On") : _("Off"));
	gtk_widget_set_visible(p->enabled_word, !managed.empty());
	gtk_label_set_text(GTK_LABEL(p->hub_note), running ? ""
			: gtk_switch_get_active(p->enabled) ? _("Waybox's agent hub isn't running.")
			: _("Off: no assistant can reach the desktop."));
	gtk_widget_set_visible(p->hub_note, !running);
	p->agents = running ? records(wb::GVariantPtr(g_dbus_proxy_get_cached_property(
			p->hub.get(), "Agents")).get()) : std::vector<Record>{};
	p->bindings = running ? records(wb::GVariantPtr(g_dbus_proxy_get_cached_property(
			p->hub.get(), "Bindings")).get()) : std::vector<Record>{};
	p->shared.clear();
	if (running)
		for (Record &g : records(wb::GVariantPtr(g_dbus_proxy_get_cached_property(
				p->hub.get(), "Grants")).get()))
			if (g.contains("window"))
				p->shared.push_back(std::move(g));
	p->providers = running ? records(wb::GVariantPtr(g_dbus_proxy_get_cached_property(
			p->hub.get(), "Providers")).get()) : std::vector<Record>{};
	p->mutes = running ? records(wb::GVariantPtr(g_dbus_proxy_get_cached_property(
			p->hub.get(), "Mutes")).get()) : std::vector<Record>{};
	p->window_mutes = running ? records(wb::GVariantPtr(g_dbus_proxy_get_cached_property(
			p->hub.get(), "WindowMutes")).get()) : std::vector<Record>{};
	fill_lists(p);
	gtk_widget_set_sensitive(p->add, running);
	gtk_widget_set_sensitive(p->stop, running);
	finish_add(p);
}

void set_enabled(Page *p, bool on) {
	std::string path = settings_to_write(p);
	if (path.empty())
		return;
	if (std::string why = edit_ini(path, [on](wb::ini::Document &doc) {
			doc.set("Agent Tools", "Enabled", on ? "true" : "false");
		}); !why.empty()) {
		not_changed(p, why);
		return;
	}
	/* Waybox starts or ends the hub as its settings are applied. */
	if (JsonObject *o = waybox_request(R"({"request":"action","action":"Reconfigure"})"))
		json_object_unref(o);
	set_status(p, on ? _("Agent tools on: assistants start at the safe profile.")
			: _("Agent tools off."));
}

void update_shell_off(Page *p) {
	guint i = gtk_drop_down_get_selected(p->client);
	bool has = i < p->clients.size() && !p->clients[i].shell_off.empty();
	gtk_widget_set_visible(GTK_WIDGET(p->shell_off), has);
}

GtkWidget *heading(const char *text) {
	GtkWidget *l = gtk_label_new(text);
	gtk_widget_add_css_class(l, "heading");
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_widget_set_margin_top(l, 8);
	return l;
}

}  // namespace

GtkWidget *build_assistants_block(Ui *ui) {
	auto *p = new Page;
	p->ui = ui;
	load_added(p);
	for (wb::AgentClient &c : wb::load_agent_clients())
		if (installed(c))
			p->clients.push_back(std::move(c));

	p->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	g_object_set_data_full(G_OBJECT(p->box), "wb-page", p, [](gpointer d) {
		auto *page = static_cast<Page *>(d);
		if (current == page)
			current = nullptr;
		delete page;
	});

	p->managed = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *managed = row_label(_("The system manages agent tools here: the settings shown "
			"gray can't be changed."));
	p->managed_why = row_label("", true);
	for (GtkWidget *l : {managed, p->managed_why}) {
		gtk_label_set_wrap(GTK_LABEL(l), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_NONE);
		gtk_box_append(GTK_BOX(p->managed), l);
	}
	gtk_box_append(GTK_BOX(p->box), p->managed);

	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *title = row_label(_("Agent tools"));
	gtk_widget_set_hexpand(title, TRUE);
	gtk_box_append(GTK_BOX(top), title);
	p->enabled_word = row_label("", true);
	gtk_box_append(GTK_BOX(top), p->enabled_word);
	p->enabled = GTK_SWITCH(gtk_switch_new());
	gtk_widget_set_tooltip_text(GTK_WIDGET(p->enabled),
			_("Lets assistants (MCP clients) see and act on the desktop, as you allow"));
	g_signal_connect(p->enabled, "notify::active", G_CALLBACK(+[](GObject *, GParamSpec *, gpointer d) {
		auto *page = static_cast<Page *>(d);
		if (!page->updating)
			set_enabled(page, gtk_switch_get_active(page->enabled));
	}), p);
	name_controls(GTK_WIDGET(p->enabled), title);
	gtk_box_append(GTK_BOX(top), GTK_WIDGET(p->enabled));
	p->stop = gtk_button_new_with_label(_("Stop All"));
	gtk_widget_add_css_class(p->stop, "destructive-action");
	gtk_widget_set_tooltip_text(p->stop, _("What the stop key does: assistants stop until you resume them"));
	g_signal_connect(p->stop, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
		stop_all(static_cast<Page *>(d));
	}), p);
	gtk_box_append(GTK_BOX(top), p->stop);
	gtk_box_append(GTK_BOX(p->box), top);
	p->hub_note = row_label("", true);
	gtk_box_append(GTK_BOX(p->box), p->hub_note);

	gtk_box_append(GTK_BOX(p->box), heading(_("Connected now")));
	p->connected = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_box_append(GTK_BOX(p->box), p->connected);
	gtk_box_append(GTK_BOX(p->box), heading(_("Bound assistants")));
	p->bound = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_box_append(GTK_BOX(p->box), p->bound);
	p->shared_heading = heading(_("Windows shared with assistants"));
	gtk_box_append(GTK_BOX(p->box), p->shared_heading);
	p->shared_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_box_append(GTK_BOX(p->box), p->shared_box);
	p->mutes_heading = heading(_("Programs you asked not to ask again"));
	gtk_box_append(GTK_BOX(p->box), p->mutes_heading);
	p->mutes_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_box_append(GTK_BOX(p->box), p->mutes_box);
	p->window_mutes_heading = heading(_("Assistants whose windows you muted"));
	gtk_box_append(GTK_BOX(p->box), p->window_mutes_heading);
	p->window_mutes_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_box_append(GTK_BOX(p->box), p->window_mutes_box);
	gtk_box_append(GTK_BOX(p->box), heading(_("Tool providers")));
	p->providers_box = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(p->providers_box), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(p->providers_box, "wb-providers");
	gtk_box_append(GTK_BOX(p->box), p->providers_box);

	/* What shows assistants' questions, forms, output and the rest. */
	gtk_box_append(GTK_BOX(p->box), heading(_("Assistants' windows")));
	GtkWidget *ui_note = row_label(_("What shows an assistant's questions, forms and progress. Automatic: "
			"the programs you installed for it, then Waybox's window. Off: the assistant is told you turned it off."), true);
	gtk_label_set_wrap(GTK_LABEL(ui_note), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(ui_note), PANGO_ELLIPSIZE_NONE);
	gtk_box_append(GTK_BOX(p->box), ui_note);
	p->ui_grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(p->ui_grid), 6);
	gtk_grid_set_column_spacing(GTK_GRID(p->ui_grid), 12);
	int ui_row = 0;
	for (const std::string &kind : wb::agent::ui_choice_kinds()) {
		GtkWidget *l = row_label(ui_kind_label(kind));
		gtk_grid_attach(GTK_GRID(p->ui_grid), l, 0, ui_row, 1, 1);
		GtkDropDown *drop = GTK_DROP_DOWN(gtk_drop_down_new(nullptr, nullptr));
		gtk_widget_set_halign(GTK_WIDGET(drop), GTK_ALIGN_START);
		gtk_widget_set_size_request(GTK_WIDGET(drop), 268, -1);  /* (as Add assistant's) */
		name_controls(GTK_WIDGET(drop), l);
		g_object_set_data_full(G_OBJECT(drop), "wb-kind", g_strdup(kind.c_str()), g_free);
		g_signal_connect(drop, "notify::selected", G_CALLBACK(+[](GObject *o, GParamSpec *, gpointer d) {
			auto *page = static_cast<Page *>(d);
			if (page->updating)
				return;
			std::string kind = static_cast<const char *>(g_object_get_data(o, "wb-kind"));
			guint i = gtk_drop_down_get_selected(GTK_DROP_DOWN(o));
			const auto &values = page->ui_values[kind];
			if (i < values.size())
				set_ui_choice(page, kind, values[i]);
		}), p);
		gtk_grid_attach(GTK_GRID(p->ui_grid), GTK_WIDGET(drop), 1, ui_row++, 1, 1);
		p->ui_drops[kind] = drop;
	}
	gtk_box_append(GTK_BOX(p->box), p->ui_grid);

	/* The interfaces programs publish on the bus, to make tools of. */
	GtkWidget *dbus_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *dbus_title = heading(_("Programs' D-Bus interfaces"));
	gtk_widget_set_hexpand(dbus_title, TRUE);
	gtk_box_append(GTK_BOX(dbus_head), dbus_title);
	p->dbus_scan = gtk_button_new_with_label(_("Look on the Bus"));
	gtk_widget_set_valign(p->dbus_scan, GTK_ALIGN_END);
	gtk_widget_set_tooltip_text(p->dbus_scan,
			_("Lists the interfaces the programs running now publish, to turn into tools"));
	g_signal_connect(p->dbus_scan, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
		dbus_scan(static_cast<Page *>(d));
	}), p);
	gtk_box_append(GTK_BOX(dbus_head), p->dbus_scan);
	gtk_box_append(GTK_BOX(p->box), dbus_head);
	GtkWidget *dbus_note = row_label(_("Turned on, an interface's methods become tools, each asked about "
			"under every profile unless you say otherwise; Waybox shows them all before any is offered."), true);
	gtk_label_set_wrap(GTK_LABEL(dbus_note), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(dbus_note), PANGO_ELLIPSIZE_NONE);
	gtk_box_append(GTK_BOX(p->box), dbus_note);
	p->dbus_box = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(p->dbus_box), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(p->dbus_box, "wb-providers");
	gtk_box_append(GTK_BOX(p->box), p->dbus_box);
	fill_dbus(p);

	/* Add assistant */
	gtk_box_append(GTK_BOX(p->box), heading(_("Add assistant")));
	GtkWidget *grid = gtk_grid_new();
	gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
	GtkStringList *names = gtk_string_list_new(nullptr);
	for (const wb::AgentClient &c : p->clients)
		gtk_string_list_append(names, c.name.c_str());
	gtk_string_list_append(names, _("Another assistant (set it up by hand)"));
	p->client = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(names), nullptr));
	g_signal_connect(p->client, "notify::selected", G_CALLBACK(+[](GObject *, GParamSpec *, gpointer d) {
		update_shell_off(static_cast<Page *>(d));
	}), p);
	auto labelled = [grid](const char *label, GtkWidget *w, int row) {
		GtkWidget *l = row_label(label);
		gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
		gtk_grid_attach(GTK_GRID(grid), w, 1, row, 1, 1);
		name_controls(w, l);
	};
	labelled(_("Assistant"), GTK_WIDGET(p->client), 0);
	p->name = GTK_ENTRY(gtk_entry_new());
	gtk_entry_set_placeholder_text(p->name, _("laptop, local model…"));
	labelled(_("Name"), GTK_WIDGET(p->name), 1);
	p->profile = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(kProfileStrings));
	gtk_widget_set_tooltip_text(GTK_WIDGET(p->profile),
			_("safe: reads and asks before acting; trusted: acts, asks for the riskiest; "
			"full: acts without asking"));
	labelled(_("Profile"), GTK_WIDGET(p->profile), 2);
	p->shell_off = GTK_CHECK_BUTTON(gtk_check_button_new_with_label(
			_("Turn off its own command tool (it then acts only through the desktop's tools)")));
	gtk_grid_attach(GTK_GRID(grid), GTK_WIDGET(p->shell_off), 1, 3, 1, 1);
	p->add = gtk_button_new_with_label(_("Add…"));
	gtk_widget_set_halign(p->add, GTK_ALIGN_START);
	gtk_widget_set_tooltip_text(p->add, _("Waybox asks you to confirm; then wbconf sets the assistant up"));
	g_signal_connect(p->add, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
		start_add(static_cast<Page *>(d));
	}), p);
	gtk_grid_attach(GTK_GRID(grid), p->add, 1, 4, 1, 1);
	gtk_box_append(GTK_BOX(p->box), grid);
	p->status = row_label("");
	gtk_label_set_wrap(GTK_LABEL(p->status), TRUE);
	gtk_label_set_ellipsize(GTK_LABEL(p->status), PANGO_ELLIPSIZE_NONE);
	gtk_label_set_selectable(GTK_LABEL(p->status), TRUE);  /* (a command to copy) */
	gtk_box_append(GTK_BOX(p->box), p->status);

	p->hub.reset(g_dbus_proxy_new_for_bus_sync(G_BUS_TYPE_SESSION, G_DBUS_PROXY_FLAGS_NONE,
			nullptr, kHub, kHubPath, kHub, nullptr, nullptr));
	if (p->hub) {
		g_signal_connect(p->hub.get(), "g-properties-changed", G_CALLBACK(+[](GDBusProxy *,
				GVariant *changed, GStrv invalidated, gpointer d) {
			hub_changed(static_cast<Page *>(d), changed, invalidated);
		}), p);
		g_signal_connect(p->hub.get(), "notify::g-name-owner", G_CALLBACK(+[](GObject *,
				GParamSpec *, gpointer d) { refresh(static_cast<Page *>(d)); }), p);
	}
	update_shell_off(p);
	refresh(p);
	current = p;
	return p->box;
}

/* For tests: "assistants:dump" -> "|tools=on|connected=LABEL:PROFILE,...|
 * bound=LABEL:PROFILE,...|status=TEXT"; "assistants:add=APP_ID,LABEL,PROFILE";
 * "assistants:revoke=LABEL"; "assistants:enable=on|off". */
std::string assistants_test(const std::string &step) {
	Page *p = current;
	if (p == nullptr)
		return "none";
	if (step.starts_with("add=")) {
		std::vector<std::string> f;
		for (auto part : std::string_view(step).substr(4) | std::views::split(','))
			f.emplace_back(part.begin(), part.end());
		if (f.size() >= 3) {
			guint at = static_cast<guint>(p->clients.size());  /* (unknown: "another") */
			for (size_t i = 0; i < p->clients.size(); ++i)
				if (p->clients[i].app_id == f[0])
					at = static_cast<guint>(i);
			gtk_drop_down_set_selected(p->client, at);
			gtk_editable_set_text(GTK_EDITABLE(p->name), f[1].c_str());
			for (guint i = 0; i < std::size(kProfiles); ++i)
				if (f[2] == kProfiles[i])
					gtk_drop_down_set_selected(p->profile, i);
			gtk_check_button_set_active(p->shell_off, f.size() > 3 && f[3] == "shelloff");
			start_add(p);
		}
	} else if (step.starts_with("revoke=")) {
		for (const Record &b : p->bindings)
			if (b.contains("label") && b.at("label") == step.substr(7) && b.contains("id"))
				revoke(p, b.at("id"));
	} else if (step.starts_with("bind=")) {
		/* "bind=CONNECTION,LABEL,PROFILE" */
		std::vector<std::string> f;
		for (auto part : std::string_view(step).substr(5) | std::views::split(','))
			f.emplace_back(part.begin(), part.end());
		if (f.size() == 3)
			bind_connected(p, f[0], f[1], f[2]);
	} else if (step.starts_with("bind_open=")) {
		/* "bind_open=CONNECTION,TEXT": its Bind form opened, TEXT typed */
		std::string_view rest = std::string_view(step).substr(10);
		size_t comma = rest.find(',');
		std::string id(rest.substr(0, comma));
		if (auto it = p->bind_forms.find(id); it != p->bind_forms.end()) {
			gtk_menu_button_popup(GTK_MENU_BUTTON(it->second.first));
			gtk_editable_set_text(GTK_EDITABLE(it->second.second),
					comma == std::string_view::npos ? "" : std::string(rest.substr(comma + 1)).c_str());
		}
	} else if (step == "bind_close") {
		for (auto &[id, form] : p->bind_forms)
			gtk_menu_button_popdown(GTK_MENU_BUTTON(form.first));
	} else if (step.starts_with("hub_changed=")) {
		/* (as the hub's PropertiesChanged for it: the values as cached) */
		std::string name = step.substr(12);
		GVariantBuilder b;
		g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
		wb::GVariantPtr v{p->hub ? g_dbus_proxy_get_cached_property(p->hub.get(), name.c_str()) : nullptr};
		g_variant_builder_add(&b, "{sv}", name.c_str(), v ? v.get() : g_variant_new_boolean(FALSE));
		wb::GVariantPtr changed{g_variant_ref_sink(g_variant_builder_end(&b))};
		hub_changed(p, changed.get(), nullptr);
	} else if (step.starts_with("unshare=")) {
		revoke(p, step.substr(8));  /* (as its Stop Sharing does) */
	} else if (step.starts_with("provider_review=")) {
		review_provider(p, step.substr(16));
	} else if (step.starts_with("provider_open=")) {
		toggle_provider(p, step.substr(14), nullptr, nullptr);
		refresh(p);
	} else if (step == "dbus_scan") {
		dbus_scan(p);
	} else if (step.starts_with("dbus_on=")) {
		if (auto it = p->dbus_switches.find(step.substr(8)); it != p->dbus_switches.end())
			gtk_switch_set_active(it->second, TRUE);
	} else if (step.starts_with("dbus_off=")) {
		if (auto it = p->dbus_switches.find(step.substr(9)); it != p->dbus_switches.end())
			gtk_switch_set_active(it->second, FALSE);
	} else if (step.starts_with("unmute=")) {
		/* "unmute=N": the Nth muted program's Unmute clicked (from 0) */
		int n = wb::parse_number<int>(step.substr(7)).value_or(0);
		for (GtkWidget *row = gtk_widget_get_first_child(p->mutes_box); row != nullptr;
				row = gtk_widget_get_next_sibling(row))
			if (n-- == 0) {
				g_signal_emit_by_name(gtk_widget_get_last_child(row), "clicked");
				break;
			}
	} else if (step.starts_with("provider_refuse=")) {
		refuse_provider(p, step.substr(16));
	} else if (step == "stop") {
		stop_all(p);
	} else if (step.starts_with("mute_windows=")) {
		/* "mute_windows=AGENT,SECONDS" (as its menu's choice does) */
		std::string_view rest = std::string_view(step).substr(13);
		size_t comma = rest.find(',');
		mute_windows(p, std::string(rest.substr(0, comma)),
				wb::parse_number<int64_t>(std::string(rest.substr(comma + 1))).value_or(300));
	} else if (step.starts_with("unmute_windows=")) {
		unmute_windows(p, step.substr(15));
	} else if (step.starts_with("ui=")) {
		/* "ui=KIND,VALUE": that entry picked in its dropdown */
		std::string_view rest = std::string_view(step).substr(3);
		size_t comma = rest.find(',');
		std::string kind(rest.substr(0, comma)), value(comma == std::string_view::npos ? "" : rest.substr(comma + 1));
		const auto &values = p->ui_values[kind];
		if (auto it = std::ranges::find(values, value); it != values.end() && p->ui_drops.contains(kind))
			gtk_drop_down_set_selected(p->ui_drops[kind], static_cast<guint>(it - values.begin()));
	} else if (step.starts_with("enable=")) {
		gtk_switch_set_active(p->enabled, step.substr(7) == "on");
	}
	if (step != "dump")
		return "";
	std::string bound;  /* LABEL:SHOWN,... */
	for (const Record &b : p->bindings)
		bound += (bound.empty() ? "" : ",") + (b.contains("label") ? b.at("label") : "") + ":" + bound_as(b);
	auto list = [](const std::vector<Record> &rs) {
		std::string out;
		for (const Record &r : rs)
			out += (out.empty() ? "" : ",") + (r.contains("label") ? r.at("label") : "") + ":" +
					(r.contains("profile") ? r.at("profile") : "");
		return out;
	};
	std::string clients;
	for (const wb::AgentClient &c : p->clients)
		clients += (clients.empty() ? "" : ",") + c.app_id;
	std::string rows, shared, searched;
	for (const Record &a : p->agents) {
		rows += (rows.empty() ? "" : ";") + connected_name(a);
		if (std::string t = through_search(a); !t.empty())
			searched += (searched.empty() ? "" : ";") + connected_name(a) + ":" + t;
	}
	if (gtk_widget_get_visible(p->shared_box))
		for (const Record &w : p->shared)
			shared += (shared.empty() ? "" : ";") + shared_name(p, w);
	std::string providers;  /* ID:STATUS:BUTTON/BUTTON;... */
	for (const Record &r : p->providers) {
		ProviderRow pr = provider_row(r);
		std::string buttons;
		for (const auto &[label, refuse] : pr.buttons)
			buttons += (buttons.empty() ? "" : "/") + label;
		providers += (providers.empty() ? "" : ";") + (r.contains("id") ? r.at("id") : "") + ":" +
				pr.status + ":" + buttons;
	}
	std::string tools;  /* ID:NAME/SENSITIVITY,...;... of the unfolded rows, as answered */
	for (const std::string &id : p->open_providers)
		if (auto it = p->tools_of.find(id); it != p->tools_of.end()) {
			wb::GVariantPtr list{g_variant_lookup_value(it->second.get(), "tools", G_VARIANT_TYPE("aa{sv}"))};
			std::string one;
			for (const Record &t : records(list.get()))
				one += (one.empty() ? "" : ",") + (t.contains("name") ? t.at("name") : "") + "/" +
						(t.contains("sensitivity") ? t.at("sensitivity") : "");
			tools += (tools.empty() ? "" : ";") + id + ":" + one;
		}
	std::string mutes;
	if (gtk_widget_get_visible(p->mutes_box))
		for (const Record &m : p->mutes)
			mutes += (mutes.empty() ? "" : ";") + mute_name(m);
	std::string ifaces;  /* NAME:on|off:SERVICE,SERVICE;... */
	std::vector<std::string> on = dbus_turned_on();
	for (const Page::Interface &i : p->interfaces) {
		std::string svc;
		for (const std::string &s : i.services)
			svc += (svc.empty() ? "" : ",") + short_service(s);
		ifaces += (ifaces.empty() ? "" : ";") + i.name + ":" +
				(std::ranges::find(on, i.name) != on.end() ? "on" : "off") + ":" + svc;
	}
	std::string switches;  /* NAME:on|off|between;... as the switches show them */
	for (const auto &[name, sw] : p->dbus_switches)
		switches += (switches.empty() ? "" : ";") + name + ":" +
				(gtk_switch_get_active(sw) != gtk_switch_get_state(sw) ? "between"
				: gtk_switch_get_active(sw) ? "on" : "off");
	std::string bind_form = "closed";  /* open:TEXT, the one open */
	for (const auto &[id, form] : p->bind_forms)
		if (GtkPopover *pop = gtk_menu_button_get_popover(GTK_MENU_BUTTON(form.first));
				pop != nullptr && GTK_WIDGET(pop) == p->bind_open)
			bind_form = std::string("open:") + gtk_editable_get_text(GTK_EDITABLE(form.second));
	std::string window_mutes;  /* LABEL:KEY;... */
	if (gtk_widget_get_visible(p->window_mutes_box))
		for (const Record &m : p->window_mutes)
			window_mutes += (window_mutes.empty() ? "" : ";") + (m.contains("label") ? m.at("label") : "") + ":" +
					(m.contains("key") ? m.at("key") : "");
	std::string muted_agents;  /* ids of connected agents shown muted */
	for (const std::string &id : p->muted_rows)
		muted_agents += (muted_agents.empty() ? "" : ",") + id;
	std::string ui;  /* KIND:SELECTED/ENTRY,ENTRY;... (entries as written; "" shown as "auto") */
	for (const std::string &kind : wb::agent::ui_choice_kinds()) {
		const auto &values = p->ui_values[kind];
		guint sel = gtk_drop_down_get_selected(p->ui_drops[kind]);
		auto name = [](const std::string &v) { return v.empty() ? std::string("auto") : v; };
		std::string entries;
		for (const std::string &v : values)
			entries += (entries.empty() ? "" : ",") + name(v);
		ui += (ui.empty() ? "" : ";") + kind + ":" + (sel < values.size() ? name(values[sel]) : "?") + "/" + entries;
	}
	std::string live;  /* what can be used now: tools,ui,stop,add,dbus,revoke */
	GtkWidget *binding = p->bindings.empty() ? nullptr : gtk_widget_get_first_child(p->bound);
	for (const auto &[what, w] : std::initializer_list<std::pair<const char *, GtkWidget *>>{
			{"tools", GTK_WIDGET(p->enabled)}, {"ui", GTK_WIDGET(p->ui_drops["ask"])},
			{"stop", p->stop}, {"add", p->add}, {"dbus", p->dbus_scan},
			{"revoke", binding ? gtk_widget_get_last_child(binding) : nullptr}})
		if (w != nullptr && gtk_widget_is_sensitive(w))
			live += (live.empty() ? "" : ",") + std::string(what);
	return std::format("|tools={}|clients={}|connected={}|bound={}|status={}|rows={}|shared={}|providers={}"
			"|provider_tools={}|mutes={}|interfaces={}|bind_form={}|fills={}|ui={}|window_mutes={}|muted_agents={}"
			"|searched={}|managed={}|live={}|dbus={}",
			gtk_switch_get_active(p->enabled) ? "on" : "off", clients, list(p->agents),
			bound, gtk_label_get_text(GTK_LABEL(p->status)), rows, shared, providers, tools,
			mutes, ifaces, bind_form, p->connected_fills, ui, window_mutes, muted_agents, searched,
			gtk_widget_get_visible(p->managed) ? std::string(gtk_label_get_text(GTK_LABEL(p->managed_why))) +
					": " + (gtk_widget_get_visible(p->enabled_word)
					? gtk_label_get_text(GTK_LABEL(p->enabled_word)) : "") : "", live, switches);
}

}  // namespace wbconf
