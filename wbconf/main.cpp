/*
 * wbconf: Waybox's settings editor. Its settings are described by a schema
 * (data/wbconf/settings.json, plus any *.json in ~/.config/waybox/wbconf)
 * and shown as one searchable list with a table of contents, in the manner
 * of VS Code's settings editor (settings_view.cpp); the theme, monitors and
 * startup programs have editors of their own. It edits the user's rc.xml in
 * place, writing only what changed (keybindings, application rules and
 * comments stay as they are), then asks a running Waybox to reload.
 *
 * All user-visible strings are wrapped in _() for translation (text domain
 * "waybox").
 */
#include "waybox/glib_ptr.hpp"
#include "wbconf_ui.hpp"
#include "version.h"

#include <csignal>

#include "waybox/setting_problems.hpp"

namespace wbconf {

void set_status(Ui *ui, const std::string &text) {
	if (ui->status != nullptr) {
		gtk_label_set_text(ui->status, text.c_str());
		/* (all of it, where the window's too narrow for it) */
		gtk_widget_set_tooltip_text(GTK_WIDGET(ui->status), text.empty() ? nullptr : text.c_str());
		g_object_set_data(G_OBJECT(ui->status), "wb-unsaved-status", nullptr);
	}
}

namespace {

bool unsaved(Ui *ui) {
	return !unsaved_changes(ui).empty();
}

const char *kUnsavedTag = "wb-unsaved-status";
/* A save that left something unsaved (or wasn't applied): its message,
 * and the number of unsaved changes then, plus one. It stays until that
 * number moves (the changes button beside it shows the count). */
const char *kSaveResultTag = "wb-save-result";

/* A status that stays until what's unsaved changes. */
void set_lasting_status(Ui *ui, const std::string &text) {
	set_status(ui, text);
	if (ui->status != nullptr)
		g_object_set_data(G_OBJECT(ui->status), kSaveResultTag,
				GINT_TO_POINTER(static_cast<int>(unsaved_changes(ui).size()) + 1));
}

}  // namespace

void refresh_save_state(Ui *ui) {
	if (ui->save == nullptr || ui->status == nullptr)
		return;
	std::vector<UnsavedChange> changes = unsaved_changes(ui);
	int n = static_cast<int>(changes.size());
	gtk_widget_set_sensitive(ui->save, n > 0);
	refresh_changes_button(ui, changes);
	refresh_problems(ui);
	bool showing = g_object_get_data(G_OBJECT(ui->status), kUnsavedTag) != nullptr;
	int kept = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(ui->status), kSaveResultTag));
	if (kept > 0 && kept - 1 == n)
		return;  /* the save's message stays */
	g_object_set_data(G_OBJECT(ui->status), kSaveResultTag, nullptr);
	if (n > 0) {
		char *t = g_strdup_printf(ngettext("%d change not saved yet",
				"%d changes not saved yet", n), n);
		set_status(ui, t);
		g_free(t);
		g_object_set_data(G_OBJECT(ui->status), kUnsavedTag, GINT_TO_POINTER(1));
	} else if (showing) {
		set_status(ui, "");
		g_object_set_data(G_OBJECT(ui->status), kUnsavedTag, nullptr);
	}
}

namespace {

/* Whether the user is here: a window of wbconf's (a dialog too) has the
 * focus. */
bool focused() {
	GListModel *all = gtk_window_get_toplevels();
	bool any = false;
	for (guint i = 0; !any && i < g_list_model_get_n_items(all); ++i) {
		gpointer w = g_list_model_get_item(all, i);
		any = gtk_window_is_active(GTK_WINDOW(w));
		g_object_unref(w);
	}
	return any;
}

/* The save state now, then every 400 ms until no window has the focus. */
void watch_save_state(Ui *ui) {
	if (ui->window == nullptr || !ui->ready)
		return;
	refresh_save_state(ui);
	if (ui->save_watch != 0 || !focused())
		return;
	ui->save_watch = g_timeout_add(400, [](gpointer data) -> gboolean {
		auto *ui = static_cast<Ui *>(data);
		if (ui->window != nullptr) {
			refresh_save_state(ui);
			if (focused())
				return G_SOURCE_CONTINUE;
		}
		ui->save_watch = 0;
		return G_SOURCE_REMOVE;
	}, ui);
}

void save(Ui *ui, const std::vector<OutsideChange> &accepted);

std::string file_names(const std::vector<OutsideChange> &files) {
	std::string names;
	for (const OutsideChange &f : files)
		names += (names.empty() ? "" : ", ") + fs::path(f.path).filename().string();
	return names;
}

/* The answer: 0 nothing done, 1 those files read again, 2 saved anyway. */
void answer_changed_outside(Ui *ui, const std::vector<OutsideChange> &files, int button) {
	if (button == 2) {
		save(ui, files);
	} else if (button == 1) {
		if (auto menu = menu_changed_outside(ui); menu &&
				std::ranges::find(files, menu->path, &OutsideChange::path) != files.end())
			populate_menu(ui);
		reread_lua_pages(ui, files);
		refresh_save_state(ui);
		set_lasting_status(ui, wb::printf_string(_("Reloaded %s. Nothing was saved."),
				file_names(files).c_str()));
	}
}

/* menu.xml or a program's file changed since it was read here: the user
 * says which version stays. */
void ask_changed_outside(Ui *ui, std::vector<OutsideChange> files) {
	std::string names = file_names(files), list;
	for (const OutsideChange &f : files)
		list += wb::tilde(f.path, home_dir()) + "\n";
	set_lasting_status(ui, std::string(_("Not saved: ")) + wb::printf_string(
			_("%s changed since it was read."), names.c_str()));
	if (ui->test_choice.starts_with("changed-")) {
		answer_changed_outside(ui, files, ui->test_choice == "changed-anyway" ? 2
				: ui->test_choice == "changed-reload" ? 1 : 0);
		return;
	}
	wb::GObjectPtr<GtkAlertDialog> dialog(gtk_alert_dialog_new("%s", files.size() == 1
			? wb::printf_string(_("%s changed since it was read"), names.c_str()).c_str()
			: _("Files changed since they were read")));
	gtk_alert_dialog_set_detail(dialog.get(), (list + "\n" + _("Reload shows what's "
			"there now and drops your changes to it. Save Anyway writes yours over it; the "
			"other version is kept in the history.")).c_str());
	const char *buttons[] = {_("Cancel"), _("Reload"), _("Save Anyway"), nullptr};
	gtk_alert_dialog_set_buttons(dialog.get(), buttons);
	gtk_alert_dialog_set_cancel_button(dialog.get(), 0);
	gtk_alert_dialog_set_default_button(dialog.get(), 0);
	struct Asked {
		Ui *ui;
		std::vector<OutsideChange> files;
	};
	gtk_alert_dialog_choose(dialog.get(), ui->window, nullptr,
			[](GObject *source, GAsyncResult *result, gpointer data) {
		std::unique_ptr<Asked> a(static_cast<Asked *>(data));
		answer_changed_outside(a->ui, a->files, gtk_alert_dialog_choose_finish(
				GTK_ALERT_DIALOG(source), result, nullptr));
	}, new Asked{ui, std::move(files)});
}

/* `accepted`: files changed by something else since they were read, to be
 * written over as they were when the user said so. */
void save(Ui *ui, const std::vector<OutsideChange> &accepted) {
	std::string path = user_rc_path();
	if (path.empty()) {
		set_lasting_status(ui, _("Could not determine the rc.xml path."));
		return;
	}
	std::error_code ec;
	fs::create_directories(fs::path(path).parent_path(), ec);

	/* Re-read the file (it may have changed since wbconf opened it) and
	 * write only what was changed here. */
	std::string problem;
	std::optional<wb::RcDocument> doc = load_document(&problem);
	if (!doc) {
		set_lasting_status(ui, problem);
		return;
	}
	/* Before anything is written: is each file as it was read? (rc.xml is
	 * read again and changed in place, so needs no asking.) */
	std::vector<OutsideChange> outside = prepare_lua_pages(ui);
	if (auto menu = menu_changed_outside(ui))
		outside.insert(outside.begin(), std::move(*menu));
	if (std::ranges::any_of(outside, [&accepted](const OutsideChange &c) {
			return std::ranges::find(accepted, c) == accepted.end();
		})) {
		ask_changed_outside(ui, std::move(outside));
		return;
	}
	for (auto &r : ui->rows)
		if (r->def->type != wb::SettingType::Custom && r->value != r->saved)
			doc->set(r->def->rc, r->value);
	wb::WayboxSettings now = collect(ui);
	wb::WayboxSettings before = ui->shown;
	/* The monitor rules as they are, to put back exactly if not kept. */
	std::string outputs_xml = doc->snapshot({"waybox", "outputs"});
	std::string hdr_xml = doc->snapshot({"waybox", "hdr"});
	/* The pointer's fix chosen: compared with rc.xml's own pointer (none,
	 * say), so the theme shown is written. */
	wb::WayboxSettings base = ui->shown;
	if (ui->gtk.pointer_to_rc) {
		base.cursor_theme = ui->gtk.rc_cursor_theme;
		base.cursor_size = ui->gtk.rc_cursor_size;
	}
	/* What changes, in words, for the history. */
	std::vector<wb::ChangeItem> words;
	for (UnsavedChange &c : unsaved_changes(ui))
		words.push_back(std::move(c.item));
	doc->apply(now, base);
	apply_bindings(ui, *doc);
	std::string err;
	if (!apply_shortcuts(ui, *doc, &err) || !apply_rules(ui, *doc, &err)) {
		set_lasting_status(ui, std::string(_("Not saved: ")) + err);
		return;
	}
	begin_save();
	if (!doc->save_file(path, &err)) {
		end_save({});
		set_lasting_status(ui, std::string(_("Not saved: ")) + err);
		return;
	}
	/* The cards from the rules as written: each knows the rule it edits by
	 * the matcher it has now. */
	{
		wb::WayboxSettings written = doc->read();
		populate_monitors(ui, written.outputs);
		populate_hdr(ui, written.hdr_outputs);
		ui->gtk.rc_cursor_theme = written.cursor_theme;
		ui->gtk.rc_cursor_size = written.cursor_size;
		ui->gtk.pointer_to_rc = false;
		ui->gtk.rc_icon_theme = written.icon_theme;
		ui->gtk.icons_to_rc = false;
	}
	ui->shown = shown_settings(ui);
	rows_saved(ui);
	bindings_saved(ui);
	populate_shortcuts(ui, &*doc);  /* the bindings as written */
	populate_rules(ui, &*doc);
	/* The rest, each its own file: the first that fails stops them, but
	 * Waybox is still told (rc.xml is written: else it would differ from
	 * what runs until the next start), and the status says both. */
	std::string not_saved;
	if (!save_sources(ui, &err)) {
		not_saved = std::string(_("but not the autostart changes: ")) + err;
	} else {
		sources_saved(ui);
		if (!apply_menu(ui, &err)) {
			not_saved = std::string(_("but not the menu: ")) + err;
		} else {
			ui->save_notes.clear();
			/* (a page that can't be saved, stopped say, doesn't keep the
			 * ones after it from being) */
			std::string page_err;
			if (!save_lua_pages(ui, accepted, &page_err))
				not_saved = std::string(_("but not a program's own settings: ")) + page_err;
			err.clear();
			std::string rest;
			if (!save_gtk(ui, &err))
				rest = std::string(_("but not the GTK settings: ")) + err;
			else if (!save_launch_options(ui, &err))
				rest = std::string(_("but not the launch options: ")) + err;
			if (!rest.empty())
				not_saved += (not_saved.empty() ? "" : "; ") + rest;
		}
	}
	/* What's still unsaved (a file that failed, those after it) wasn't
	 * part of it. */
	for (const UnsavedChange &c : unsaved_changes(ui))
		if (auto it = std::ranges::find_if(words, [&c](const wb::ChangeItem &w) {
				return w.where == c.item.where && w.before == c.item.before &&
						w.after == c.item.after;
			}); it != words.end())
			words.erase(it);
	std::string not_kept = end_save(std::move(words));
	forget_reset(ui);
	refresh_save_state(ui);
	if (not_saved.empty()) {
		stop_moved_programs(ui);
		g_timeout_add_once(800, [](gpointer data) {
			refresh_output_manager_notice(static_cast<Ui *>(data));
		}, ui);
	}
	ReloadResult reload = reload_waybox();
	using K = ReloadResult;
	bool running = reload.kind == K::Applied || reload.kind == K::Signalled;
	std::string status;
	switch (reload.kind) {
	case K::Applied:
		status = _("Saved and applied.");
		break;
	case K::Signalled:
		status = _("Saved; asked Waybox to reload.");
		break;
	case K::Refused:
		status = wb::printf_string(_("Saved, but Waybox kept its current settings: %s"),
				reload.error.c_str());
		break;
	case K::Several:
		status = wb::printf_string(_("Saved to %s (not reloaded: several Waybox sessions run, and "
				"this wbconf isn't in one)."), path.c_str());
		break;
	case K::NoWaybox:
		status = wb::printf_string(_("Saved to %s (no running waybox to reload)."), path.c_str());
		break;
	}
	if (!not_saved.empty())
		status = std::string(_("Saved rc.xml")) +
				(reload.kind == K::Applied ? _(" and applied it, ") : ", ") + not_saved +
				(reload.kind == K::Refused
						? std::string(" ") + _("Waybox kept its current settings: ") + reload.error
						: std::string());
	if (!not_kept.empty())
		status += std::string(" ") + _("This save can't be undone here; the old files are beside "
				"the new ones, as .bak. The history couldn't be written: ") + not_kept;
	set_status(ui, status);
	if (ui->status != nullptr)
		g_object_set_data(G_OBJECT(ui->status), kUnsavedTag, nullptr);
	if (ui->status != nullptr && (!not_saved.empty() || reload.kind == K::Refused))
		g_object_set_data(G_OBJECT(ui->status), kSaveResultTag,
				GINT_TO_POINTER(static_cast<int>(unsaved_changes(ui).size()) + 1));
	/* Monitors changed and in use: keep them, or have the old ones back
	 * if no one answers (a mode the monitor can't show hides the dialog). */
	if (running && reload.kind != K::Refused &&
			(now.outputs != before.outputs || now.hdr_outputs != before.hdr_outputs))
		ask_keep_monitors(ui, outputs_xml, hdr_xml);
	if (not_saved.empty() && !ui->save_notes.empty() && ui->status != nullptr) {
		std::string text = gtk_label_get_text(ui->status);
		for (const std::string &note : ui->save_notes)
			text += " " + note;
		set_status(ui, text);
	}
}

}  // namespace

void on_save(GtkButton *, gpointer data) {
	save(static_cast<Ui *>(data), {});
}

void on_close(GtkButton *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	gtk_window_close(ui->window);
}

std::string reload_editors(Ui *ui, const std::vector<std::string> &undone) {
	std::string problem;
	std::optional<wb::RcDocument> doc = load_document(&problem);
	if (!doc)
		return problem;
	/* Switches set from the files: nothing is asked about them. */
	bool ready = std::exchange(ui->ready, false);
	forget_reset(ui);
	reload_gtk(ui);
	populate(ui, doc->read(), &*doc);
	reload_sources(ui);
	reload_launch_options();
	reload_lua_pages(ui, undone);
	ui->ready = ready;
	/* It couldn't be read when wbconf started, and can now. */
	ui->loaded = true;
	if (ui->load_problem != nullptr)
		gtk_widget_set_visible(ui->load_problem, FALSE);
	refresh_save_state(ui);
	return {};
}

namespace {

/* Read rc.xml again, dropping changes not saved. */
void reload_from_file(Ui *ui) {
	if (std::string problem = reload_editors(ui); !problem.empty()) {
		set_status(ui, problem);
		return;
	}
	set_status(ui, _("Reloaded from rc.xml."));
}

void on_reload(GtkButton *, gpointer data) {
	reload_from_file(static_cast<Ui *>(data));
}

/* Open rc.xml in the default text editor (VS Code's "Open Settings
 * (JSON)"). */
void on_open_rc(GtkButton *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	std::string path = user_rc_path();
	if (path.empty() || !fs::exists(path)) {
		set_status(ui, _("There's no rc.xml of your own yet: Save creates it."));
		return;
	}
	GFile *file = g_file_new_for_path(path.c_str());
	GtkFileLauncher *launcher = gtk_file_launcher_new(file);
	gtk_file_launcher_launch(launcher, ui->window, nullptr, nullptr, nullptr);
	g_object_unref(launcher);
	g_object_unref(file);
}

gboolean on_shortcut_save(GtkWidget *, GVariant *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	if (gtk_widget_get_sensitive(ui->save))
		on_save(nullptr, ui);
	return TRUE;
}

gboolean on_shortcut_find(GtkWidget *, GVariant *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	gtk_widget_grab_focus(GTK_WIDGET(ui->search));
	return TRUE;
}

GtkWidget *menu_button_item(const char *label, GCallback cb, Ui *ui, GtkWidget *pop) {
	GtkWidget *b = gtk_button_new_with_label(label);
	gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
	gtk_widget_set_halign(gtk_button_get_child(GTK_BUTTON(b)), GTK_ALIGN_START);
	g_signal_connect(b, "clicked", cb, ui);
	g_signal_connect_swapped(b, "clicked", G_CALLBACK(gtk_popover_popdown), pop);
	return b;
}

}  // namespace

gboolean on_close_request(GtkWindow *window, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	if (!unsaved(ui))
		return FALSE;  /* close */
	GtkAlertDialog *dialog = gtk_alert_dialog_new("%s", _("Discard unsaved changes?"));
	const char *buttons[] = {_("Cancel"), _("Discard"), nullptr};
	gtk_alert_dialog_set_buttons(dialog, buttons);
	gtk_alert_dialog_set_cancel_button(dialog, 0);
	gtk_alert_dialog_set_default_button(dialog, 0);
	gtk_alert_dialog_choose(dialog, window, nullptr,
			[](GObject *source, GAsyncResult *result, gpointer data) {
		auto *ui = static_cast<Ui *>(data);
		int button = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source), result,
				nullptr);
		if (button == 1) {
			ui->loaded = false;  /* nothing left to lose */
			gtk_window_destroy(ui->window);
		}
	}, ui);
	g_object_unref(dialog);
	return TRUE;  /* keep it open until answered */
}

void build_window(GtkApplication *app, Ui *ui) {
	ui->window = GTK_WINDOW(gtk_application_window_new(app));
	gtk_window_set_title(ui->window, _("Waybox Settings"));
	gtk_window_set_default_size(ui->window, 880, 620);

	/* An explicit header bar: GTK then owns a proper, draggable client-side
	 * titlebar that drives compositor move/maximize correctly (GTK doesn't
	 * implement server-side decorations). The search box sits in it. */
	GtkWidget *header = gtk_header_bar_new();
	gtk_window_set_titlebar(ui->window, header);
	GtkWidget *search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(search),
			_("Search settings (@modified, @problems, @id:...)"));
	gtk_widget_set_size_request(search, 420, -1);
	gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), search);
	ui->search = GTK_SEARCH_ENTRY(search);
	/* Typing anywhere searches, as in VS Code. */
	gtk_search_entry_set_key_capture_widget(ui->search, GTK_WIDGET(ui->window));

	/* Open rc.xml, and a menu for the rest. */
	GtkWidget *menu = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "open-menu-symbolic");
	gtk_widget_set_tooltip_text(menu, _("Menu"));
	GtkWidget *pop = gtk_popover_new();
	GtkWidget *pbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_box_append(GTK_BOX(pbox), menu_button_item(_("History"), G_CALLBACK(on_history), ui, pop));
	gtk_box_append(GTK_BOX(pbox), menu_button_item(_("Compare with Defaults"),
			G_CALLBACK(+[](GtkButton *, gpointer d) {
		show_compare(static_cast<Ui *>(d), "rc.xml");
	}), ui, pop));
	gtk_box_append(GTK_BOX(pbox), menu_button_item(_("Reload from rc.xml"),
			G_CALLBACK(on_reload), ui, pop));
	gtk_box_append(GTK_BOX(pbox), menu_button_item(_("Reset All to Defaults"),
			G_CALLBACK(on_reset_all), ui, pop));
	/* Which builds these are (git describe), for bug reports. */
	gtk_box_append(GTK_BOX(pbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	std::string running = running_waybox_version();
	std::string about = std::string(_("wbconf ")) + WB_BUILD_VERSION + "\n" +
			(running.empty() ? std::string(_("Waybox: not known (not started from Waybox)"))
			                 : std::string(_("Waybox (running) ")) + running);
	GtkWidget *versions = gtk_label_new(about.c_str());
	gtk_label_set_xalign(GTK_LABEL(versions), 0);
	gtk_label_set_selectable(GTK_LABEL(versions), TRUE);
	gtk_widget_add_css_class(versions, "dim-label");
	gtk_widget_set_margin_start(versions, 8);
	gtk_widget_set_margin_end(versions, 8);
	gtk_widget_set_margin_top(versions, 4);
	gtk_widget_set_margin_bottom(versions, 4);
	gtk_box_append(GTK_BOX(pbox), versions);
	gtk_popover_set_child(GTK_POPOVER(pop), pbox);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), pop);
	gtk_header_bar_pack_end(GTK_HEADER_BAR(header), menu);
	/* Text, not an icon: clearer, and not at the mercy of icon themes. */
	GtkWidget *open_rc = gtk_button_new_with_label(_("Edit rc.xml"));
	gtk_widget_set_tooltip_text(open_rc, _("Open rc.xml in a text editor"));
	g_signal_connect(open_rc, "clicked", G_CALLBACK(on_open_rc), ui);
	gtk_header_bar_pack_end(GTK_HEADER_BAR(header), open_rc);

	/* Ctrl+S saves, Ctrl+F searches (Esc in the search clears it). */
	GtkEventController *keys = gtk_shortcut_controller_new();
	gtk_shortcut_controller_set_scope(GTK_SHORTCUT_CONTROLLER(keys), GTK_SHORTCUT_SCOPE_GLOBAL);
	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(
			gtk_shortcut_trigger_parse_string("<Control>s"),
			gtk_callback_action_new(on_shortcut_save, ui, nullptr)));
	gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys), gtk_shortcut_new(
			gtk_shortcut_trigger_parse_string("<Control>f"),
			gtk_callback_action_new(on_shortcut_find, ui, nullptr)));
	gtk_widget_add_controller(GTK_WIDGET(ui->window), keys);

	GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_window_set_child(ui->window, vbox);
	gtk_box_append(GTK_BOX(vbox), build_settings_view(ui));
	gtk_box_append(GTK_BOX(vbox), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

	/* Action row + status line. */
	GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_margin_start(actions, 12);
	gtk_widget_set_margin_end(actions, 12);
	gtk_widget_set_margin_top(actions, 8);
	gtk_widget_set_margin_bottom(actions, 8);

	gtk_box_append(GTK_BOX(actions), build_changes_button(ui));
	GtkWidget *status = gtk_label_new("");
	gtk_widget_set_hexpand(status, TRUE);
	gtk_widget_set_halign(status, GTK_ALIGN_START);
	gtk_label_set_ellipsize(GTK_LABEL(status), PANGO_ELLIPSIZE_END);
	ui->status = GTK_LABEL(status);
	gtk_box_append(GTK_BOX(actions), status);
	gtk_box_append(GTK_BOX(actions), build_undo_reset_button(ui));

	GtkWidget *close = gtk_button_new_with_label(_("Close"));
	g_signal_connect(close, "clicked", G_CALLBACK(on_close), ui);
	gtk_box_append(GTK_BOX(actions), close);

	GtkWidget *save = gtk_button_new_with_label(_("Save & Apply"));
	gtk_widget_add_css_class(save, "suggested-action");
	g_signal_connect(save, "clicked", G_CALLBACK(on_save), ui);
	gtk_box_append(GTK_BOX(actions), save);
	ui->save = save;

	gtk_box_append(GTK_BOX(vbox), actions);

	std::string problem;
	std::optional<wb::RcDocument> doc = load_document(&problem);
	populate(ui, doc ? doc->read() : wb::WayboxSettings{}, doc ? &*doc : nullptr);
	ui->loaded = doc.has_value();
	if (!ui->loaded) {
		/* A full-width banner above the list; Save stays off. */
		gtk_widget_set_sensitive(save, FALSE);
		GtkWidget *banner = gtk_label_new(problem.c_str());
		gtk_label_set_wrap(GTK_LABEL(banner), TRUE);
		gtk_label_set_xalign(GTK_LABEL(banner), 0);
		gtk_widget_add_css_class(banner, "error");
		gtk_widget_set_margin_top(banner, 8);
		gtk_widget_set_margin_start(banner, 12);
		gtk_widget_set_margin_end(banner, 12);
		gtk_box_prepend(GTK_BOX(vbox), banner);
		ui->load_problem = banner;
	}
	g_signal_connect(ui->window, "close-request", G_CALLBACK(on_close_request), ui);
	ui->ready = true;
	if (const char *choice = getenv("WBCONF_TEST_CHOICE"))
		ui->test_choice = choice;
	if (const char *set = getenv("WBCONF_TEST_SET")) {
		if (test_values_need_monitors(set))
			monitors_test_wait(ui);
		apply_test_values(ui, set);
	}
	if (const char *toc = getenv("WBCONF_TEST_TOC"))
		start_toc_script(ui, toc);
	/* The custom editors (theme, monitors, programs) change in many ways:
	 * check now and then rather than wire every widget, while the user is
	 * here (a window of wbconf's has the focus). */
	watch_save_state(ui);
	g_signal_connect_swapped(ui->window, "notify::is-active",
			G_CALLBACK(+[](Ui *ui) { watch_save_state(ui); }), ui);
	g_signal_connect_swapped(ui->window, "destroy", G_CALLBACK(+[](Ui *ui) {
		ui->window = nullptr;
	}), ui);
	/* WBCONF_CATEGORY=id opens at a category, WBCONF_SEARCH=text with a
	 * search (screenshots, tests). */
	if (const char *q = getenv("WBCONF_SEARCH"))
		gtk_editable_set_text(GTK_EDITABLE(ui->search), q);
	if (const char *cat = getenv("WBCONF_CATEGORY")) {
		g_object_set_data_full(G_OBJECT(ui->window), "wb-category", g_strdup(cat), g_free);
		g_timeout_add_once(300, [](gpointer data) {
			auto *ui = static_cast<Ui *>(data);
			focus_category(ui, static_cast<const char *>(
					g_object_get_data(G_OBJECT(ui->window), "wb-category")));
		}, ui);
	}
	gtk_window_present(ui->window);
}

void on_activate(GtkApplication *app, gpointer data) {
	/* wbconf's own icons where installed (a prefix the theme may not
	 * search), or $WBCONF_ICONS_DIR (run from the build: data/icons). */
	if (GdkDisplay *display = gdk_display_get_default()) {
		GtkIconTheme *icons = gtk_icon_theme_get_for_display(display);
		const char *dev = getenv("WBCONF_ICONS_DIR");
		gtk_icon_theme_add_search_path(icons, dev != nullptr && *dev ? dev : WB_ICONS_DIR);
	}
	auto *ui = static_cast<Ui *>(data);
	/* wbconf runs once: launching it again brings the open window to the
	 * front (building a second one over the same state broke the first). */
	if (ui->window != nullptr) {
		gtk_window_present(ui->window);
		return;
	}
	build_window(app, ui);
}

}  // namespace wbconf

using namespace wbconf;

int main(int argc, char **argv) {
	setlocale(LC_ALL, "");
#ifdef LOCALEDIR
	bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
	bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
#endif
	textdomain(GETTEXT_PACKAGE);

	/* Launch options put in effect again where they aren't (a package
	 * updated an entry, an app rewrote its own): at each start, and on its
	 * own, without a display, at session start (the session script). */
	if (argc == 2 && strcmp(argv[1], "--apply-launch-options") == 0) {
		LaunchCheck check = check_launch_options();
		for (const std::string &line : check.done)
			printf("%s\n", line.c_str());
		for (const std::string &line : check.errors)
			fprintf(stderr, "wbconf: %s\n", line.c_str());
		return check.errors.empty() ? 0 : 1;
	}
	{
		LaunchCheck check = check_launch_options();
		for (const std::string &line : check.done)
			fprintf(stderr, "wbconf: launch options: %s\n", line.c_str());
		for (const std::string &line : check.errors)
			fprintf(stderr, "wbconf: launch options: %s\n", line.c_str());
	}

	/* A page's process that ended is an error to show, not wbconf's end. */
	signal(SIGPIPE, SIG_IGN);
	keep_rc_saves();
	Ui ui;
	GtkApplication *app = gtk_application_new("org.waybox.wbconf",
			G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect(app, "activate", G_CALLBACK(on_activate), &ui);
	int status = g_application_run(G_APPLICATION(app), argc, argv);
	g_object_unref(app);
	return status;
}
