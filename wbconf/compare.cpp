/*
 * Files compared, line by line: rc.xml, menu.xml and the autostart script
 * with Waybox's defaults (the menu's "Compare with Defaults"), and a file
 * before and after a save (the history's "View Changes"). A setting's own
 * default is on its row: under it while searching @modified, and in its
 * menu (settings_view.cpp).
 */
#include "wbconf_ui.hpp"

#include <fstream>
#include <iterator>

#include "../agent/line_diff.hpp"
#include "waybox/glib_ptr.hpp"

namespace wbconf {

namespace {

std::optional<std::string> read_whole(const std::string &path) {
	std::ifstream in(path, std::ios::binary);
	if (path.empty() || !in)
		return std::nullopt;
	return std::string(std::istreambuf_iterator<char>(in), {});
}

struct DiffWindow {
	GtkWidget *window = nullptr, *note = nullptr, *scroll = nullptr;
	GtkTextBuffer *text = nullptr;
};

DiffWindow make_window(GtkWindow *parent, const std::string &title) {
	DiffWindow w;
	w.window = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(w.window), title.c_str());
	gtk_window_set_transient_for(GTK_WINDOW(w.window), parent);
	gtk_window_set_modal(GTK_WINDOW(w.window), TRUE);
	gtk_window_set_default_size(GTK_WINDOW(w.window), 760, 520);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	w.note = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(w.note), TRUE);
	gtk_label_set_xalign(GTK_LABEL(w.note), 0);
	gtk_box_append(GTK_BOX(box), w.note);
	GtkWidget *view = gtk_text_view_new();
	gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 8);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 6);
	w.text = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
	/* Tints over the theme's own text and background, light or dark. */
	gtk_text_buffer_create_tag(w.text, "added", "paragraph-background", "rgba(46,194,126,0.22)",
			nullptr);
	gtk_text_buffer_create_tag(w.text, "removed", "paragraph-background", "rgba(224,27,36,0.20)",
			nullptr);
	gtk_text_buffer_create_tag(w.text, "place", "foreground", "#888888", nullptr);
	w.scroll = gtk_scrolled_window_new();
	gtk_widget_set_vexpand(w.scroll, TRUE);
	gtk_widget_add_css_class(w.scroll, "wb-script");
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(w.scroll), view);
	gtk_box_append(GTK_BOX(box), w.scroll);
	gtk_window_set_child(GTK_WINDOW(w.window), box);
	close_on_escape(w.window);
	return w;
}

/* `before` → `after` in the window; the lines added and removed. */
std::pair<size_t, size_t> fill(const DiffWindow &w, const std::string &before,
		const std::string &after) {
	wb::agent::LineDiff d = wb::agent::line_diff(before, after, "");
	gtk_text_buffer_set_text(w.text, "", 0);
	gtk_widget_set_visible(w.scroll, !d.text.empty());
	/* Its two first lines name the file: the window does. */
	size_t at = 0;
	for (int n = 0; n < 2 && at < d.text.size(); ++n)
		at = d.text.find('\n', at) + 1;
	while (at < d.text.size()) {
		size_t end = d.text.find('\n', at);
		std::string line = d.text.substr(at, end - at);
		const char *tag = line.starts_with('+') ? "added" : line.starts_with('-') ? "removed"
				: line.starts_with("@@") ? "place" : nullptr;
		wb::GCharPtr valid(g_utf8_make_valid(line.c_str(), -1));
		std::string shown = std::string(valid.get()) + "\n";
		GtkTextIter i;
		gtk_text_buffer_get_end_iter(w.text, &i);
		gtk_text_buffer_insert_with_tags_by_name(w.text, &i, shown.c_str(), -1, tag, nullptr);
		at = end + 1;
	}
	return {d.added, d.removed};
}

struct Compared {
	const char *name;
	std::string yours, shipped;
};

std::vector<Compared> compared_files() {
	fs::path dir = fs::path(user_rc_path()).parent_path();
	return {{"rc.xml", user_rc_path(), system_rc_path()},
			{"menu.xml", (dir / "menu.xml").string(), default_menu_path()},
			{"autostart", (dir / "autostart").string(), default_autostart_path()}};
}

std::string last_note;  /* tests */

void show_file(const DiffWindow &w, const Compared &f) {
	std::optional<std::string> yours = read_whole(f.yours), shipped = read_whole(f.shipped);
	std::string note;
	std::string where = wb::tilde(f.yours, home_dir());
	std::error_code ec;
	if (!shipped)
		note = wb::printf_string(_("Waybox's default %s couldn't be read."), f.name);
	else if (!yours && fs::exists(f.yours, ec))
		note = wb::printf_string(_("%s couldn't be read."), where.c_str());
	else if (!yours)
		note = wb::printf_string(_("You have no %s of your own: Waybox uses its default."), f.name);
	else if (*yours == *shipped)
		note = wb::printf_string(_("%s is the same as Waybox's default."), where.c_str());
	bool both = yours && shipped;
	auto [added, removed] = fill(w, both ? *shipped : "", both ? *yours : "");
	if (note.empty())
		note = wb::printf_string(_("%s, as saved: %zu lines only in yours (+), %zu only in "
				"Waybox's default (−)."), where.c_str(), added, removed);
	gtk_label_set_text(GTK_LABEL(w.note), note.c_str());
	last_note = note;
}

}  // namespace

void close_on_escape(GtkWidget *window) {
	GtkEventController *keys = gtk_shortcut_controller_new();
	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(
			gtk_shortcut_trigger_parse_string("Escape"),
			gtk_named_action_new("window.close")));
	gtk_widget_add_controller(window, keys);
}

void show_file_change(GtkWindow *parent, const std::string &path,
		const std::optional<std::string> &before, const std::optional<std::string> &after) {
	DiffWindow w = make_window(parent, _("What the Save Changed"));
	std::string where = wb::tilde(path, home_dir());
	fill(w, before.value_or(""), after.value_or(""));
	std::string note = !before ? wb::printf_string(_("%s was made by this save."), where.c_str())
			: !after ? wb::printf_string(_("%s was removed by this save."), where.c_str())
			: *before == *after ? wb::printf_string(_("Only %s's permissions changed."), where.c_str())
			: wb::printf_string(_("%s: removed (−) and added (+) by this save."), where.c_str());
	gtk_label_set_text(GTK_LABEL(w.note), note.c_str());
	last_note = note;
	gtk_window_present(GTK_WINDOW(w.window));
}

void show_compare(Ui *ui, const std::string &file) {
	DiffWindow w = make_window(ui->window, _("Compare with Defaults"));
	std::vector<const char *> names;
	auto *files = new std::vector<Compared>(compared_files());
	guint chosen = 0;
	for (const Compared &f : *files) {
		if (file == f.name)
			chosen = static_cast<guint>(names.size());
		names.push_back(f.name);
	}
	names.push_back(nullptr);
	GtkWidget *pick = gtk_drop_down_new_from_strings(names.data());
	gtk_widget_set_halign(pick, GTK_ALIGN_START);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(pick), chosen);
	gtk_box_prepend(GTK_BOX(gtk_window_get_child(GTK_WINDOW(w.window))), pick);
	struct Shown {
		DiffWindow w;
		std::unique_ptr<std::vector<Compared>> files;
	};
	auto *s = new Shown{w, std::unique_ptr<std::vector<Compared>>(files)};
	g_object_set_data_full(G_OBJECT(w.window), "wb-shown", s, [](gpointer d) {
		delete static_cast<Shown *>(d);
	});
	g_signal_connect(pick, "notify::selected", G_CALLBACK(+[](GtkDropDown *dd, GParamSpec *,
			gpointer d) {
		auto *s = static_cast<Shown *>(d);
		if (guint n = gtk_drop_down_get_selected(dd); n < s->files->size())
			show_file(s->w, (*s->files)[n]);
	}), s);
	show_file(w, (*files)[chosen]);
	gtk_window_present(GTK_WINDOW(w.window));
}

std::string compare_test_note() {
	return last_note;
}

}  // namespace wbconf
