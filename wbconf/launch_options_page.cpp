/*
 * Launch Options (#605): extra arguments and environment variables for an
 * installed application, given through its desktop entry so that every
 * launcher uses them. The rules are waybox/launch_options.cpp; here are the
 * page, the files, and the check that keeps them current: run when wbconf
 * starts, and once at session start (wbconf --apply-launch-options, from
 * the session script).
 *
 * Any installed entry can be given options; nothing here knows any
 * application. An entry that's D-Bus activated, or a Flatpak, is said
 * plainly in the page, and still editable.
 */
#include "wbconf_ui.hpp"

#include <cerrno>
#include <unordered_map>

#include "waybox/app_menu.hpp"
#include "waybox/atomic_file.hpp"
#include "waybox/glib_ptr.hpp"
#include "waybox/launch_options.hpp"
#include "waybox/setting_problems.hpp"

namespace wbconf {

namespace L = wb::launch;

namespace {

constexpr size_t kMaxEntryBytes = 256 * 1024;
constexpr size_t kMaxStoreBytes = 1024 * 1024;

std::string config_home() {
	const char *xdg = getenv("XDG_CONFIG_HOME");
	return xdg && *xdg ? xdg : home_dir() + "/.config";
}

std::string store_path() {
	return config_home() + "/waybox/launch-options";
}

std::string trimmed(std::string_view s) {
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
		s.remove_prefix(1);
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
		s.remove_suffix(1);
	return std::string(s);
}

/* The applications folders: the user's, where the overrides go, and the
 * system's, in order (the first with an id is its source). */
struct Index {
	std::string user_dir;
	std::unordered_map<std::string, std::string> user, system;  /* id -> path */
};

Index index_apps() {
	Index ix;
	const char *data_home = getenv("XDG_DATA_HOME");
	ix.user_dir = data_home && data_home[0] == '/' ? std::string(data_home) + "/applications"
			: home_dir().empty() ? std::string() : home_dir() + "/.local/share/applications";
	if (!ix.user_dir.empty())
		for (const wb::DesktopFile &f : wb::desktop_files(ix.user_dir))
			ix.user.try_emplace(f.id, f.path);
	for (const std::string &dir : wb::application_dirs(data_home, getenv("HOME"),
			getenv("XDG_DATA_DIRS"))) {
		if (dir == ix.user_dir)
			continue;
		for (const wb::DesktopFile &f : wb::desktop_files(dir))
			ix.system.try_emplace(f.id, f.path);
	}
	return ix;
}

std::string text_hash(const std::string &text) {
	wb::GCharPtr sum(g_compute_checksum_for_data(G_CHECKSUM_SHA256,
			reinterpret_cast<const guchar *>(text.data()), text.size()));
	return std::string("sha256:") + sum.get();
}

std::optional<std::string> read_entry(const std::string &path) {
	return wb::read_regular_file(path, kMaxEntryBytes);
}

/* Where the user's file for `id` is, or goes. */
std::string user_path(const Index &ix, const std::string &id) {
	auto it = ix.user.find(id);
	return it != ix.user.end() ? it->second : ix.user_dir + "/" + id;
}

L::Files files_for(const Index &ix, const std::string &id) {
	L::Files f;
	if (auto it = ix.user.find(id); it != ix.user.end())
		f.user = read_entry(it->second);
	if (auto it = ix.system.find(id); it != ix.system.end()) {
		f.source = read_entry(it->second);
		if (f.source) {
			f.source_path = it->second;
			f.source_hash = text_hash(*f.source);
		}
	}
	return f;
}

bool apply_step(const std::string &path, const L::Step &step, std::string *error) {
	switch (step.kind) {
	case L::Step::Kind::Nothing:
		return true;
	case L::Step::Kind::Write: {
		std::error_code ec;
		fs::create_directories(fs::path(path).parent_path(), ec);
		return write_file_atomic(path, step.text, error);
	}
	case L::Step::Kind::Delete:
		return remove_file(path, error);
	}
	return true;
}

std::string problem_text(const L::Problem &p) {
	switch (p.kind) {
	case L::Problem::Kind::None:
		break;
	case L::Problem::Kind::Quote:
		return _("a quote in the arguments isn't closed");
	case L::Problem::Kind::EnvName:
		return wb::printf_string(_("“%s” isn't a variable name (letters, digits "
				"and _, not starting with a digit)"), p.detail.c_str());
	}
	return "";
}

bool write_store(const std::string &old, const std::map<std::string, L::Stored> &entries,
		std::string *error) {
	std::error_code ec;
	fs::create_directories(fs::path(store_path()).parent_path(), ec);
	return write_file_atomic(store_path(), L::store_text(old, entries), error);
}

/* ---- The page ---------------------------------------------------------- */

struct App {
	std::string id, name, icon, flatpak;
	std::string user_path;    /* the user's file ("" none) */
	std::string source_path;  /* the system's ("" none) */
	bool generated = false;   /* the user's file is wbconf's */
	bool dbus = false;
	bool installed = true;    /* false: only stored options name it */
	std::string base_exec;    /* its Exec without the saved options */
	int actions = 0;
	GtkWidget *row = nullptr;
	GtkWidget *badge = nullptr;
};

/* What's typed for an application, not saved yet. */
struct Edit {
	std::string args, env;  /* the env: VARIABLE=value lines */
};

struct Parsed {
	L::Options options;
	std::string bad_line;  /* a line that isn't VARIABLE=value */
};

Parsed parse_edit(const Edit &e) {
	Parsed p;
	p.options.args = trimmed(e.args);
	size_t at = 0;
	while (at <= e.env.size()) {
		size_t nl = e.env.find('\n', at);
		std::string line = trimmed(std::string_view(e.env).substr(at,
				nl == std::string::npos ? std::string::npos : nl - at));
		if (!line.empty()) {
			size_t eq = line.find('=');
			if (eq == std::string::npos || eq == 0) {
				if (p.bad_line.empty())
					p.bad_line = line;
			} else {
				p.options.env[trimmed(line.substr(0, eq))] = trimmed(line.substr(eq + 1));
			}
		}
		if (nl == std::string::npos)
			break;
		at = nl + 1;
	}
	return p;
}

Edit edit_of(const L::Options &o) {
	Edit e;
	e.args = o.args;
	for (const auto &[name, value] : o.env)
		e.env += name + "=" + value + "\n";
	if (!e.env.empty())
		e.env.pop_back();
	return e;
}

/* Why typed options can't be saved ("" when they can). */
std::string edit_problem(const Parsed &p) {
	if (!p.bad_line.empty())
		return wb::printf_string(_("“%s” isn't VARIABLE=value"), p.bad_line.c_str());
	return problem_text(L::options_problem(p.options));
}

struct Page {
	Ui *ui = nullptr;
	std::vector<App> apps;
	std::map<std::string, L::Stored> saved;
	std::map<std::string, Edit> pending;
	std::string selected;
	std::string user_dir;  /* where the user's entries are */
	GtkWidget *box = nullptr, *search = nullptr, *only_set = nullptr, *list = nullptr;
	GtkWidget *placeholder = nullptr, *editor = nullptr, *title = nullptr, *from = nullptr;
	GtkWidget *args = nullptr, *env = nullptr, *runs = nullptr, *runs_more = nullptr;
	GtkWidget *notes = nullptr, *status = nullptr, *remove = nullptr, *empty = nullptr;
	bool updating = false;
};

Page *current = nullptr;

App *find_app(Page *p, const std::string &id) {
	for (App &a : p->apps)
		if (a.id == id)
			return &a;
	return nullptr;
}

const L::Options *saved_options(Page *p, const std::string &id) {
	auto it = p->saved.find(id);
	return it != p->saved.end() ? &it->second.options : nullptr;
}

/* The options for `id` as the page has them: typed, else saved. */
L::Options options_now(Page *p, const std::string &id) {
	if (auto it = p->pending.find(id); it != p->pending.end())
		return parse_edit(it->second).options;
	const L::Options *s = saved_options(p, id);
	return s != nullptr ? *s : L::Options{};
}

std::string home_relative(const std::string &path) {
	return wb::tilde(path, home_dir());
}

void load_apps(Page *p) {
	std::optional<std::string> store = wb::read_regular_file(store_path(), kMaxStoreBytes);
	p->saved = store ? L::parse_store(*store) : std::map<std::string, L::Stored>{};
	Index ix = index_apps();
	p->user_dir = ix.user_dir;
	std::set<std::string> ids;
	for (const auto &[id, path] : ix.user)
		ids.insert(id);
	for (const auto &[id, path] : ix.system)
		ids.insert(id);
	const char *loc = setlocale(LC_MESSAGES, nullptr);
	std::vector<std::string> langs = wb::locale_names(loc ? loc : "");
	p->apps.clear();
	for (const std::string &id : ids) {
		auto u = ix.user.find(id);
		auto s = ix.system.find(id);
		std::optional<std::string> user = u != ix.user.end() ? read_entry(u->second) : std::nullopt;
		std::optional<std::string> source = s != ix.system.end() ? read_entry(s->second)
				: std::nullopt;
		const std::optional<std::string> &shown = user ? user : source;
		wb::DesktopEntry e;
		if (!shown || !wb::parse_desktop_entry(*shown, langs, e))
			continue;
		/* Applications only, not one the user's file hides (removed). */
		if (!e.application || e.hidden || (e.exec.empty() && !e.dbus_activatable))
			continue;
		App a;
		a.id = id;
		a.name = e.name.empty() ? id : e.name;
		a.icon = e.icon;
		a.flatpak = e.flatpak;
		a.dbus = e.dbus_activatable;
		a.user_path = user ? u->second : "";
		a.source_path = source ? s->second : "";
		a.generated = user && L::marker(*user).has_value();
		/* What the options go into: the user's own file without them, or
		 * the source a generated one is made from. */
		std::string base = user && !a.generated ? *user : source ? *source : *user;
		if (user && !a.generated)
			if (const L::Options *o = saved_options(p, id))
				base = L::entry_without(base, *o);
		a.base_exec = L::entry_exec(base);
		a.actions = L::entry_action_count(base);
		p->apps.push_back(std::move(a));
	}
	/* Options kept for an application that isn't installed (now): listed,
	 * so they can be seen and removed. */
	for (const auto &[id, s] : p->saved) {
		if (find_app(p, id) != nullptr)
			continue;
		App a;
		a.id = id;
		a.name = id;
		a.installed = false;
		p->apps.push_back(std::move(a));
	}
	std::ranges::sort(p->apps, [](const App &a, const App &b) {
		int c = g_utf8_collate(a.name.c_str(), b.name.c_str());
		return c != 0 ? c < 0 : a.id < b.id;
	});
}

GtkWidget *caption(const std::string &text) {
	GtkWidget *l = gtk_label_new(text.c_str());
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_widget_add_css_class(l, "dim-label");
	gtk_widget_add_css_class(l, "caption");
	return l;
}

void add_note(Page *p, const char *icon, const std::string &text, const char *css) {
	GtkWidget *note = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(note, css);
	GtkWidget *img = gtk_image_new_from_icon_name(icon);
	gtk_widget_set_valign(img, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(note), img);
	GtkWidget *label = gtk_label_new(text.c_str());
	gtk_label_set_xalign(GTK_LABEL(label), 0);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_widget_set_hexpand(label, TRUE);
	gtk_box_append(GTK_BOX(note), label);
	gtk_box_append(GTK_BOX(p->notes), note);
}

void refresh_badge(Page *p, App &a) {
	if (a.badge == nullptr)
		return;
	bool pending = p->pending.contains(a.id);
	bool set = !options_now(p, a.id).empty();
	gtk_widget_remove_css_class(a.badge, "warning");
	if (pending) {
		gtk_label_set_text(GTK_LABEL(a.badge), _("Not saved"));
		gtk_widget_add_css_class(a.badge, "warning");
	} else {
		gtk_label_set_text(GTK_LABEL(a.badge), _("Options set"));
	}
	gtk_widget_set_visible(a.badge, pending || set);
}

/* The editor brought up to date with what's typed (or saved). */
void refresh_editor(Page *p) {
	App *a = find_app(p, p->selected);
	gtk_widget_set_visible(p->editor, a != nullptr);
	gtk_widget_set_visible(p->placeholder, a == nullptr);
	if (a == nullptr)
		return;
	char *m = g_markup_printf_escaped("<b>%s</b>  <span alpha=\"60%%\" font_family=\"monospace\" "
			"size=\"small\">%s</span>", a->name.c_str(), a->id.c_str());
	gtk_label_set_markup(GTK_LABEL(p->title), m);
	g_free(m);
	std::string from;
	if (!a->installed)
		from = _("Not installed now: the options are kept for when it is.");
	else if (!a->user_path.empty() && !a->generated)
		from = wb::printf_string(_("Your own entry, %s"), home_relative(a->user_path).c_str());
	else
		from = wb::printf_string(_("Installed as %s"), home_relative(a->source_path).c_str());
	gtk_label_set_text(GTK_LABEL(p->from), from.c_str());

	auto it = p->pending.find(a->id);
	Parsed parsed = it != p->pending.end() ? parse_edit(it->second)
			: Parsed{options_now(p, a->id), ""};
	std::string problem = edit_problem(parsed);

	/* What runs: the Exec with these options, as a launcher reads it. */
	std::optional<std::string> runs = problem.empty() && !a->base_exec.empty()
			? L::exec_with(a->base_exec, parsed.options, a->flatpak) : std::nullopt;
	gtk_label_set_text(GTK_LABEL(p->runs), runs ? L::exec_shown(*runs).c_str()
			: a->base_exec.empty() ? "" : L::exec_shown(a->base_exec).c_str());
	gtk_widget_set_visible(gtk_widget_get_parent(p->runs), !a->base_exec.empty());
	std::string more = a->actions > 0 ? wb::printf_string(ngettext(
			"Its other action gets the same options.", "Its %d other actions get the same options.",
			static_cast<unsigned long>(a->actions)), a->actions) : std::string();
	gtk_label_set_text(GTK_LABEL(p->runs_more), more.c_str());
	gtk_widget_set_visible(p->runs_more, !more.empty());

	while (GtkWidget *c = gtk_widget_get_first_child(p->notes))
		gtk_box_remove(GTK_BOX(p->notes), c);
	if (!problem.empty())
		add_note(p, "dialog-error-symbolic", std::string(_("Can't be saved: ")) + problem + ".",
				"wb-problem");
	else if (!a->base_exec.empty() && !L::exec_with(a->base_exec, parsed.options, a->flatpak))
		add_note(p, "dialog-warning-symbolic", _("Its command can't be read (a quote isn't "
				"closed), so the options can't be added to it."), "wb-problem");
	if (a->dbus)
		add_note(p, "dialog-information-symbolic", _("This application is started over D-Bus "
				"(DBusActivatable), and launchers that do so don't run its command: the options "
				"take effect only where it's started by its command."), "wb-changed");
	if (!a->flatpak.empty() && L::flatpak_runs_id(a->base_exec, a->flatpak))
		add_note(p, "dialog-information-symbolic", wb::printf_string(_("A Flatpak app: the "
				"arguments go to the app, after its id in the flatpak command. Variables may "
				"not reach inside its sandbox; flatpak override --user --env=VARIABLE=value %s "
				"sets them for it."), a->flatpak.c_str()), "wb-changed");
	else if (!a->flatpak.empty())
		add_note(p, "dialog-information-symbolic", wb::printf_string(_("A Flatpak app whose "
				"command doesn't name it (%s): arguments here go to the program its command "
				"starts, which may not be the app. For variables: flatpak override --user "
				"--env=VARIABLE=value %s"), a->flatpak.c_str(), a->flatpak.c_str()),
				"wb-changed");
	gtk_widget_set_visible(p->notes, gtk_widget_get_first_child(p->notes) != nullptr);

	const L::Options *saved = saved_options(p, a->id);
	std::string status;
	if (it != p->pending.end())
		status = parsed.options.empty() ? _("Not saved yet: Save & Apply takes the options away.")
				: _("Not saved yet: Save & Apply puts them in effect.");
	else if (saved == nullptr)
		status = _("No options: it starts as installed.");
	else if (!a->installed)
		status = "";
	else if (!a->user_path.empty() && !a->generated)
		status = _("In effect, added to your own entry. Removing them takes out just what "
				"was added.");
	else
		status = wb::printf_string(_("In effect through %s, a copy of the installed entry "
				"that wbconf keeps up to date."), home_relative(a->user_path.empty()
				? p->user_dir + "/" + a->id : a->user_path).c_str());
	gtk_label_set_text(GTK_LABEL(p->status), status.c_str());
	gtk_widget_set_sensitive(p->remove, saved != nullptr || !parsed.options.empty() ||
			!parsed.bad_line.empty());
}

void on_edit(Page *p) {
	if (p->updating || p->selected.empty())
		return;
	Edit e;
	e.args = gtk_editable_get_text(GTK_EDITABLE(p->args));
	GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->env));
	GtkTextIter a, b;
	gtk_text_buffer_get_bounds(buf, &a, &b);
	wb::GCharPtr text(gtk_text_buffer_get_text(buf, &a, &b, FALSE));
	e.env = text.get();
	Parsed parsed = parse_edit(e);
	const L::Options *saved = saved_options(p, p->selected);
	bool same = parsed.bad_line.empty() && (saved != nullptr ? parsed.options == *saved
			: parsed.options.empty());
	if (same)
		p->pending.erase(p->selected);
	else
		p->pending[p->selected] = e;
	if (App *app = find_app(p, p->selected))
		refresh_badge(p, *app);
	refresh_editor(p);
	refresh_save_state(p->ui);
}

/* The editor's fields from what's typed or saved for the selected app. */
void fill_fields(Page *p) {
	p->updating = true;
	auto it = p->pending.find(p->selected);
	Edit e = it != p->pending.end() ? it->second : edit_of(options_now(p, p->selected));
	gtk_editable_set_text(GTK_EDITABLE(p->args), e.args.c_str());
	gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->env)), e.env.c_str(), -1);
	p->updating = false;
	refresh_editor(p);
}

bool matches(Page *p, const App &a) {
	if (gtk_check_button_get_active(GTK_CHECK_BUTTON(p->only_set)) &&
			!p->pending.contains(a.id) && !p->saved.contains(a.id))
		return false;
	std::string q = gtk_editable_get_text(GTK_EDITABLE(p->search));
	if (q.empty())
		return true;
	wb::GCharPtr needle(g_utf8_casefold(q.c_str(), -1));
	for (const std::string *s : {&a.name, &a.id}) {
		wb::GCharPtr hay(g_utf8_casefold(s->c_str(), -1));
		if (strstr(hay.get(), needle.get()) != nullptr)
			return true;
	}
	return false;
}

void refilter(Page *p) {
	gtk_list_box_invalidate_filter(GTK_LIST_BOX(p->list));
	bool any = std::ranges::any_of(p->apps, [p](const App &a) { return matches(p, a); });
	gtk_widget_set_visible(p->empty, !any);
}

GtkWidget *app_row(App &a) {
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(row, "wb-launch-row");
	GtkWidget *img = !a.icon.empty() && a.icon[0] == '/' ? gtk_image_new_from_file(a.icon.c_str())
			: gtk_image_new_from_icon_name(!a.icon.empty() ? a.icon.c_str()
					: "application-x-executable");
	gtk_image_set_pixel_size(GTK_IMAGE(img), 24);
	gtk_box_append(GTK_BOX(row), img);
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand(text, TRUE);
	GtkWidget *name = gtk_label_new(a.name.c_str());
	gtk_label_set_xalign(GTK_LABEL(name), 0);
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(text), name);
	GtkWidget *id = gtk_label_new(a.id.c_str());
	gtk_label_set_xalign(GTK_LABEL(id), 0);
	gtk_label_set_ellipsize(GTK_LABEL(id), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_add_css_class(id, "dim-label");
	gtk_widget_add_css_class(id, "caption");
	gtk_box_append(GTK_BOX(text), id);
	gtk_box_append(GTK_BOX(row), text);
	a.badge = gtk_label_new("");
	gtk_widget_add_css_class(a.badge, "wb-badge");
	gtk_widget_set_valign(a.badge, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(row), a.badge);
	a.row = row;
	return row;
}

void fill_list(Page *p) {
	while (GtkWidget *c = gtk_widget_get_first_child(p->list))
		gtk_list_box_remove(GTK_LIST_BOX(p->list), c);
	for (App &a : p->apps) {
		gtk_list_box_append(GTK_LIST_BOX(p->list), app_row(a));
		GtkWidget *lrow = gtk_widget_get_parent(a.row);
		g_object_set_data_full(G_OBJECT(lrow), "wb-id", g_strdup(a.id.c_str()), g_free);
		refresh_badge(p, a);
		if (a.id == p->selected)
			gtk_list_box_select_row(GTK_LIST_BOX(p->list), GTK_LIST_BOX_ROW(lrow));
	}
	refilter(p);
}

void select_app(Page *p, const std::string &id) {
	App *a = find_app(p, id);
	if (a == nullptr || a->row == nullptr)
		return;
	gtk_list_box_select_row(GTK_LIST_BOX(p->list),
			GTK_LIST_BOX_ROW(gtk_widget_get_parent(a->row)));
}

void on_selected(GtkListBox *, GtkListBoxRow *row, gpointer data) {
	auto *p = static_cast<Page *>(data);
	const char *id = row != nullptr
			? static_cast<const char *>(g_object_get_data(G_OBJECT(row), "wb-id")) : nullptr;
	std::string now = id != nullptr ? id : "";
	if (now == p->selected && row != nullptr)
		return;
	p->selected = now;
	fill_fields(p);
}

void on_remove(GtkButton *, gpointer data) {
	auto *p = static_cast<Page *>(data);
	gtk_editable_set_text(GTK_EDITABLE(p->args), "");
	gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->env)), "", -1);
}

GtkWidget *field_label(const char *text) {
	GtkWidget *l = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(l), 1);
	gtk_widget_set_valign(l, GTK_ALIGN_START);
	gtk_widget_set_margin_top(l, 6);
	return l;
}

GtkWidget *build_editor(Page *p) {
	GtkWidget *ed = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_add_css_class(ed, "wb-launch-editor");
	p->title = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(p->title), 0);
	gtk_label_set_ellipsize(GTK_LABEL(p->title), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(ed), p->title);
	p->from = caption("");
	gtk_label_set_selectable(GTK_LABEL(p->from), TRUE);
	gtk_box_append(GTK_BOX(ed), p->from);

	GtkWidget *grid = gtk_grid_new();
	gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
	gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
	gtk_widget_set_margin_top(grid, 4);
	GtkWidget *args_label = field_label(_("Arguments"));
	gtk_grid_attach(GTK_GRID(grid), args_label, 0, 0, 1, 1);
	p->args = gtk_entry_new();
	gtk_widget_set_hexpand(p->args, TRUE);
	gtk_widget_add_css_class(p->args, "monospace");
	gtk_entry_set_placeholder_text(GTK_ENTRY(p->args), "--ozone-platform=wayland");
	g_signal_connect_swapped(p->args, "changed", G_CALLBACK(on_edit), p);
	gtk_grid_attach(GTK_GRID(grid), p->args, 1, 0, 1, 1);
	name_controls(p->args, args_label);
	gtk_grid_attach(GTK_GRID(grid), caption(_("Placed right after the program (a Flatpak "
			"app's: after its id). Quote as in a terminal: --title='Two words'.")), 1, 1, 1, 1);
	GtkWidget *env_label = field_label(_("Environment"));
	gtk_grid_attach(GTK_GRID(grid), env_label, 0, 2, 1, 1);
	GtkWidget *frame = gtk_frame_new(nullptr);
	p->env = gtk_text_view_new();
	gtk_widget_add_css_class(p->env, "monospace");
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(p->env), 6);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(p->env), 4);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(p->env), 4);
	gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(p->env), FALSE);
	gtk_widget_set_size_request(p->env, -1, 64);
	gtk_frame_set_child(GTK_FRAME(frame), p->env);
	name_controls(p->env, env_label);
	g_signal_connect_swapped(gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->env)), "changed",
			G_CALLBACK(on_edit), p);
	gtk_grid_attach(GTK_GRID(grid), frame, 1, 2, 1, 1);
	gtk_grid_attach(GTK_GRID(grid), caption(_("One VARIABLE=value a line, such as "
			"GDK_SCALE=2.")), 1, 3, 1, 1);
	GtkWidget *runs_label = field_label(_("Runs"));
	gtk_grid_attach(GTK_GRID(grid), runs_label, 0, 4, 1, 1);
	GtkWidget *runs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_margin_top(runs_box, 6);
	p->runs = gtk_label_new("");
	gtk_label_set_xalign(GTK_LABEL(p->runs), 0);
	gtk_label_set_wrap(GTK_LABEL(p->runs), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(p->runs), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_selectable(GTK_LABEL(p->runs), TRUE);
	gtk_widget_add_css_class(p->runs, "monospace");
	gtk_box_append(GTK_BOX(runs_box), p->runs);
	p->runs_more = caption("");
	gtk_box_append(GTK_BOX(runs_box), p->runs_more);
	gtk_grid_attach(GTK_GRID(grid), runs_box, 1, 4, 1, 1);
	/* The "Runs" caption goes with its line. */
	g_object_bind_property(runs_box, "visible", runs_label, "visible", G_BINDING_SYNC_CREATE);
	gtk_box_append(GTK_BOX(ed), grid);

	p->notes = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_box_append(GTK_BOX(ed), p->notes);

	GtkWidget *bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_set_margin_top(bottom, 2);
	p->status = caption("");
	gtk_widget_set_hexpand(p->status, TRUE);
	gtk_widget_set_valign(p->status, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(bottom), p->status);
	p->remove = gtk_button_new_with_label(_("Remove Options"));
	gtk_widget_set_valign(p->remove, GTK_ALIGN_CENTER);
	g_signal_connect(p->remove, "clicked", G_CALLBACK(on_remove), p);
	gtk_box_append(GTK_BOX(bottom), p->remove);
	gtk_box_append(GTK_BOX(ed), bottom);
	return ed;
}

}  // namespace

/* ---- The check: every stored option in effect ------------------------- */

LaunchCheck check_launch_options() {
	LaunchCheck out;
	std::optional<std::string> text = wb::read_regular_file(store_path(), kMaxStoreBytes);
	if (!text)
		return out;
	std::map<std::string, L::Stored> stored = L::parse_store(*text);
	Index ix = index_apps();
	bool changed = false;
	for (auto &[id, s] : stored) {
		if (L::Problem pr = L::options_problem(s.options); pr.kind != L::Problem::Kind::None) {
			out.errors.push_back(id + ": " + problem_text(pr));
			continue;
		}
		L::Files f = files_for(ix, id);
		L::Step step = L::plan(f, s.options, s.options);
		std::string path = user_path(ix, id), error;
		if (!apply_step(path, step, &error)) {
			out.errors.push_back(id + ": " + error);
			continue;
		}
		using K = L::Step::Kind;
		if (step.kind == K::Delete)
			out.done.push_back(id + ": " + _("its entry isn't installed now: the copy is removed "
					"(the options are kept)"));
		else if (step.kind == K::Write && step.mode == L::Mode::InPlace)
			out.done.push_back(id + ": " + wb::printf_string(_("put back in %s"), path.c_str()));
		else if (step.kind == K::Write)
			out.done.push_back(id + ": " + wb::printf_string(f.user ? _("made again from %s")
					: _("written from %s"), f.source_path.c_str()));
		if (step.mode != s.mode) {
			s.mode = step.mode;
			changed = true;
		}
	}
	std::string error;
	if (changed && !write_store(*text, stored, &error))
		out.errors.push_back(store_path() + ": " + error);
	return out;
}

/* ---- The page's place in wbconf ---------------------------------------- */

GtkWidget *build_launch_options_block(Ui *ui) {
	auto *p = new Page;
	p->ui = ui;
	load_apps(p);
	p->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_set_size_request(p->box, 560, -1);
	g_object_set_data_full(G_OBJECT(p->box), "wb-page", p, [](gpointer d) {
		auto *page = static_cast<Page *>(d);
		if (current == page)
			current = nullptr;
		delete page;
	});
	current = p;

	GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	p->search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(p->search),
			_("Find an application"));
	name_control(p->search, _("Find an application"));
	gtk_widget_set_hexpand(p->search, TRUE);
	g_signal_connect_swapped(p->search, "search-changed", G_CALLBACK(refilter), p);
	gtk_box_append(GTK_BOX(top), p->search);
	p->only_set = gtk_check_button_new_with_label(_("Only those with options"));
	g_signal_connect_swapped(p->only_set, "toggled", G_CALLBACK(refilter), p);
	gtk_box_append(GTK_BOX(top), p->only_set);
	gtk_box_append(GTK_BOX(p->box), top);

	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
			GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 140);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 260);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_widget_add_css_class(scroll, "wb-launch-list");
	GtkWidget *overlay = gtk_overlay_new();
	p->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(p->list), GTK_SELECTION_SINGLE);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(p->list), [](GtkListBoxRow *row, gpointer d) {
		auto *page = static_cast<Page *>(d);
		auto *id = static_cast<const char *>(g_object_get_data(G_OBJECT(row), "wb-id"));
		App *a = id != nullptr ? find_app(page, id) : nullptr;
		return a != nullptr && matches(page, *a) ? TRUE : FALSE;
	}, p, nullptr);
	g_signal_connect(p->list, "row-selected", G_CALLBACK(on_selected), p);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), p->list);
	p->empty = gtk_label_new(p->apps.empty() ? _("No installed applications were found.")
			: _("No application matches."));
	gtk_widget_add_css_class(p->empty, "dim-label");
	gtk_widget_set_halign(p->empty, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(p->empty, GTK_ALIGN_CENTER);
	gtk_widget_set_can_target(p->empty, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), p->empty);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), overlay);
	gtk_box_append(GTK_BOX(p->box), scroll);

	p->placeholder = caption(_("Pick an application to give it extra arguments or "
			"environment variables."));
	gtk_box_append(GTK_BOX(p->box), p->placeholder);
	p->editor = build_editor(p);
	gtk_box_append(GTK_BOX(p->box), p->editor);
	fill_list(p);
	refresh_editor(p);
	return p->box;
}

void launch_options_changes(Ui *, const std::string &where, GtkWidget *target,
		std::vector<UnsavedChange> &out) {
	Page *p = current;
	if (p == nullptr)
		return;
	for (const auto &[id, e] : p->pending) {
		const App *a = find_app(p, id);
		const L::Options *saved = saved_options(p, id);
		std::string before = saved != nullptr ? L::summary(*saved) : "";
		std::string after = L::summary(parse_edit(e).options);
		out.push_back({{where + " \xE2\x80\xBA " + (a != nullptr ? a->name : id),
				before.empty() ? _("none") : before, after.empty() ? _("none") : after},
				a != nullptr && a->row != nullptr ? a->row : target});
	}
}

bool launch_options_set() {
	return current != nullptr && (!current->saved.empty() || !current->pending.empty());
}

bool save_launch_options(Ui *, std::string *error) {
	Page *p = current;
	if (p == nullptr || p->pending.empty())
		return true;
	for (const auto &[id, e] : p->pending) {
		std::string problem = edit_problem(parse_edit(e));
		if (!problem.empty()) {
			const App *a = find_app(p, id);
			*error = (a != nullptr ? a->name : id) + ": " + problem;
			return false;
		}
	}
	/* The store as it is now (it may have changed since the page read it). */
	std::string old = wb::read_regular_file(store_path(), kMaxStoreBytes).value_or("");
	std::map<std::string, L::Stored> stored = L::parse_store(old);
	Index ix = index_apps();
	bool ok = true;
	for (auto it = p->pending.begin(); it != p->pending.end();) {
		const std::string &id = it->first;
		L::Options want = parse_edit(it->second).options;
		auto was = stored.find(id);
		std::optional<L::Options> before = was != stored.end()
				? std::optional(was->second.options) : std::nullopt;
		L::Step step = L::plan(files_for(ix, id), before, want);
		std::string why;
		if (!apply_step(user_path(ix, id), step, &why)) {
			const App *a = find_app(p, id);
			*error = (a != nullptr ? a->name : id) + ": " + why;
			ok = false;
			break;
		}
		if (want.empty())
			stored.erase(id);
		else
			stored[id] = {want, step.mode};
		it = p->pending.erase(it);
	}
	/* What was done is recorded, even when one failed. */
	std::string why;
	if (!write_store(old, stored, &why)) {
		if (ok)
			*error = store_path() + ": " + why;
		ok = false;
	}
	std::string selected = p->selected;
	load_apps(p);
	fill_list(p);
	p->selected = selected;
	select_app(p, selected);
	fill_fields(p);
	return ok;
}

namespace {

/* The list and the fields drawn again, on the same application. */
void redraw(Page *p) {
	std::string selected = p->selected;
	fill_list(p);
	p->selected = selected;
	select_app(p, selected);
	fill_fields(p);
}

}  // namespace

void reload_launch_options() {
	if (Page *p = current) {
		p->pending.clear();
		load_apps(p);
		redraw(p);
	}
}

int launch_options_count() {
	if (current == nullptr)
		return 0;
	std::set<std::string> ids;
	for (const auto &[id, s] : current->saved)
		ids.insert(id);
	for (const auto &[id, e] : current->pending)
		ids.insert(id);
	/* (one already emptied, not saved yet, has none) */
	std::erase_if(ids, [](const std::string &id) {
		auto it = current->pending.find(id);
		return it != current->pending.end() && it->second.args.empty() && it->second.env.empty();
	});
	return static_cast<int>(ids.size());
}

void reset_launch_options() {
	Page *p = current;
	if (p == nullptr)
		return;
	p->pending.clear();
	for (const auto &[id, s] : p->saved)
		p->pending[id] = Edit{};
	redraw(p);
}

Restore keep_launch_edits() {
	if (current == nullptr)
		return [] {};
	return [pending = current->pending, selected = current->selected] {
		if (Page *p = current) {
			p->pending = pending;
			p->selected = selected;
			redraw(p);
		}
	};
}

std::string launch_options_test(const std::string &step) {
	Page *p = current;
	if (p == nullptr)
		return "none";
	if (step.starts_with("pick=")) {
		select_app(p, step.substr(5));
	} else if (step.starts_with("args=")) {
		gtk_editable_set_text(GTK_EDITABLE(p->args), step.substr(5).c_str());
	} else if (step.starts_with("env=")) {
		std::string text = step.substr(4);
		std::ranges::replace(text, '|', '\n');
		gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(p->env)),
				text.c_str(), -1);
	} else if (step == "remove") {
		g_signal_emit_by_name(p->remove, "clicked");
	} else if (step.starts_with("search=")) {
		gtk_editable_set_text(GTK_EDITABLE(p->search), step.substr(7).c_str());
	} else if (step == "only-set") {
		gtk_check_button_set_active(GTK_CHECK_BUTTON(p->only_set), TRUE);
	} else if (step == "dump") {
		/* "|ID=SUMMARY[*]..." (those with options; * not saved), then the
		 * editor: "|selected=ID|runs=...|note=...|status=...|shown=N". */
		std::string out;
		int shown = 0;
		for (const App &a : p->apps) {
			shown += matches(p, a) ? 1 : 0;
			bool pending = p->pending.contains(a.id);
			if (!pending && !p->saved.contains(a.id))
				continue;
			out += "|" + a.id + "=" + L::summary(options_now(p, a.id)) + (pending ? "*" : "");
		}
		out += "|selected=" + p->selected;
		if (gtk_widget_get_visible(p->editor)) {
			out += std::string("|runs=") + gtk_label_get_text(GTK_LABEL(p->runs));
			for (GtkWidget *n = gtk_widget_get_first_child(p->notes); n != nullptr;
					n = gtk_widget_get_next_sibling(n))
				out += std::string("|note=") + gtk_label_get_text(GTK_LABEL(
						gtk_widget_get_last_child(n)));
			out += std::string("|status=") + gtk_label_get_text(GTK_LABEL(p->status));
		}
		out += "|shown=" + std::to_string(shown);
		return out;
	}
	return "";
}

}  // namespace wbconf
