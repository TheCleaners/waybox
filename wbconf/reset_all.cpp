/*
 * Reset All to Defaults (#404): the areas that differ from Waybox's
 * defaults listed first, each with what will happen to it and a check to
 * leave it out; what it never touches named. Only the editors change:
 * nothing is written until Save & Apply, and Undo Reset (beside the status
 * line, until then) brings back what they held, changes not saved yet
 * included. Once saved, the history undoes it (history_window.cpp).
 */
#include "wbconf_ui.hpp"

#include <algorithm>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "waybox/glib_ptr.hpp"

namespace wbconf {

namespace {

struct Area {
	const char *id;  /* for tests */
	std::string title, what;
	std::function<Restore(Ui *)> keep;
	std::function<void(Ui *)> reset;
};

/* Switches set from code: no questions asked about them, as at loading. */
struct Quiet {
	Ui *ui;
	bool was;
	explicit Quiet(Ui *u) : ui(u), was(std::exchange(u->ready, false)) {}
	~Quiet() { ui->ready = was; }
	Quiet(const Quiet &) = delete;
	Quiet &operator=(const Quiet &) = delete;
};

std::string counted(const char *one, const char *many, int n) {
	return wb::printf_string(ngettext(one, many, n), n);
}

Restore keep_rows(Ui *ui) {
	std::vector<std::optional<std::string>> values;
	for (auto &r : ui->rows)
		values.push_back(r->value);
	return [ui, values] { set_row_values(ui, values); };
}

Restore keep_theme(Ui *ui) {
	GtkListBoxRow *row = gtk_list_box_get_selected_row(ui->theme_list);
	int index = row != nullptr ? gtk_list_box_row_get_index(row) : -1;
	return [ui, index] {
		gtk_list_box_select_row(ui->theme_list,
				index >= 0 ? gtk_list_box_get_row_at_index(ui->theme_list, index) : nullptr);
	};
}

Restore keep_monitors(Ui *ui) {
	std::map<std::string, bool> hdr;
	for (auto &[name, check] : ui->hdr)
		hdr[name] = gtk_check_button_get_active(check) != FALSE;
	return [ui, outputs = collect(ui).outputs, hdr, others = ui->hdr_others] {
		populate_monitors(ui, outputs);
		for (auto &[name, check] : ui->hdr)
			if (auto it = hdr.find(name); it != hdr.end())
				gtk_check_button_set_active(check, it->second);
		ui->hdr_others = others;
	};
}

void reset_monitors(Ui *ui) {
	populate_monitors(ui, {});
	for (auto &[name, check] : ui->hdr)
		gtk_check_button_set_active(check, FALSE);
	ui->hdr_others.clear();
}

/* The areas not at their defaults now. */
std::vector<Area> areas(Ui *ui) {
	std::vector<Area> out;
	wb::WayboxSettings now = collect(ui);
	int set = static_cast<int>(std::ranges::count_if(ui->rows, [](const auto &r) {
		return r->def->type != wb::SettingType::Custom && r->value.has_value();
	}));
	if (set > 0)
		out.push_back({"settings", _("Settings"), counted("%d setting back to its default",
				"%d settings back to their defaults", set), keep_rows, reset_all_rows});
	if (now.theme_name)
		out.push_back({"theme", _("Theme"), wb::printf_string(_("%s no longer chosen: Waybox's own look"),
				now.theme_name->c_str()), keep_theme, [](Ui *ui) {
			/* (unselect_all does nothing in a list that always has one) */
			gtk_list_box_select_row(ui->theme_list, nullptr);
		}});
	if (int n = static_cast<int>(now.outputs.size()); n > 0 || now.hdr_outputs)
		out.push_back({"monitors", _("Monitors"), n > 0 ? counted("%d monitor's settings removed",
				"%d monitors' settings removed", n) : std::string(_("HDR off")),
				keep_monitors, reset_monitors});
	int started = static_cast<int>(std::ranges::count_if(ui->programs, [](const auto &r) {
		return !r->removed && gtk_switch_get_active(r->on);
	}));
	int bound = static_cast<int>(std::ranges::count_if(ui->bindings, [](const auto &b) {
		return gtk_switch_get_active(b->on) != FALSE;
	}));
	if (started + bound > 0 || now.input_method) {
		std::vector<std::string> parts;
		if (started > 0)
			parts.push_back(counted("%d program no longer started with the session",
					"%d programs no longer started with the session", started));
		if (bound > 0)
			parts.push_back(counted("%d program's key removed", "%d programs' keys removed", bound));
		if (now.input_method)
			parts.push_back(_("no input method"));
		std::string what;
		for (const std::string &p : parts)
			what += (what.empty() ? "" : ", ") + p;
		out.push_back({"programs", _("Programs and Input Method"), what, keep_program_edits,
				[](Ui *ui) {
			for (auto &r : ui->programs)
				gtk_switch_set_active(r->on, FALSE);
			for (auto &b : ui->bindings)
				gtk_switch_set_active(b->on, FALSE);
			choose_input_method(ui, "");
		}});
	}
	if (int n = shortcuts_from_default(ui); n > 0)
		out.push_back({"shortcuts", _("Shortcuts"), counted(
				"%d key or mouse binding back to Waybox's own",
				"%d key and mouse bindings back to Waybox's own", n),
				keep_shortcut_edits, reset_shortcuts});
	if (int n = rules_from_default(ui); n > 0)
		out.push_back({"rules", _("Window Rules"), counted("%d rule removed", "%d rules removed", n),
				keep_rule_edits, reset_rules});
	if (menu_from_default(ui))
		out.push_back({"menu", _("Menu"), _("Your menu replaced with Waybox's own"),
				keep_menu_edits, reset_menu});
	if (int n = gtk_from_default(ui); n > 0)
		out.push_back({"gtk", _("Applications (GTK)"), counted(
				"%d choice back to the system's (other desktops share it)",
				"%d choices back to the system's (other desktops share them)", n),
				keep_gtk_edits, reset_gtk});
	if (int n = launch_options_count(); n > 0)
		out.push_back({"launch", _("Launch Options"), counted("Removed from %d application",
				"Removed from %d applications", n),
				[](Ui *) { return keep_launch_edits(); }, [](Ui *) { reset_launch_options(); }});
	return out;
}

/* Editors whose defaults can't be read here: named, not left out in
 * silence. */
std::string without_defaults() {
	std::string out;
	auto add = [&out](const char *name) { out += (out.empty() ? "" : ", ") + std::string(name); };
	std::error_code ec;
	if (!wb::RcDocument::load_file(system_rc_path())) {
		add(_("Shortcuts"));
		add(_("Window Rules"));
	}
	if (!fs::exists(default_menu_path(), ec))
		add(_("Menu"));
	if (!gtk_defaults_known())
		add(_("Applications (GTK)"));
	return out;
}

/* Every change not saved, as text: whether anything changed since. */
std::string state_text(Ui *ui) {
	std::string out;
	for (const UnsavedChange &c : unsaved_changes(ui))
		out += c.item.where + "\x1f" + c.item.before + "\x1f" + c.item.after + "\n";
	return out;
}

void reset(Ui *ui, const std::vector<Area> &chosen) {
	std::vector<Restore> back;
	for (const Area &a : chosen)
		back.push_back(a.keep(ui));
	{
		Quiet quiet(ui);
		for (const Area &a : chosen)
			a.reset(ui);
	}
	preview_refresh(ui);
	ui->undo_reset = [ui, back] {
		Quiet quiet(ui);
		for (const Restore &r : back)
			r();
	};
	ui->after_reset = state_text(ui);
	gtk_widget_set_visible(ui->undo_reset_button, TRUE);
	refresh_save_state(ui);
}

void undo_now(Ui *ui) {
	if (!ui->undo_reset)
		return;
	auto back = std::exchange(ui->undo_reset, nullptr);
	back();
	forget_reset(ui);
	preview_refresh(ui);
	refresh_save_state(ui);
}

GtkWidget *wrapped(const char *text, bool dim) {
	GtkWidget *l = gtk_label_new(text);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_max_width_chars(GTK_LABEL(l), 58);
	if (dim)
		gtk_widget_add_css_class(l, "dim-label");
	return l;
}

struct Dialog {
	Ui *ui;
	std::vector<Area> areas;
	std::vector<GtkWidget *> checks;
	GtkWidget *window = nullptr, *go = nullptr;
};

Dialog *open_dialog = nullptr;

void on_check(GtkCheckButton *, gpointer data) {
	auto *d = static_cast<Dialog *>(data);
	gtk_widget_set_sensitive(d->go, std::ranges::any_of(d->checks, [](GtkWidget *c) {
		return gtk_check_button_get_active(GTK_CHECK_BUTTON(c)) != FALSE;
	}));
}

void on_go(GtkButton *, gpointer data) {
	auto *d = static_cast<Dialog *>(data);
	std::vector<Area> chosen;
	for (size_t i = 0; i < d->areas.size(); ++i)
		if (gtk_check_button_get_active(GTK_CHECK_BUTTON(d->checks[i])))
			chosen.push_back(d->areas[i]);
	Ui *ui = d->ui;
	gtk_window_destroy(GTK_WINDOW(d->window));  /* d is gone from here on */
	reset(ui, chosen);
}

void on_undo_reset(GtkButton *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	if (state_text(ui) == ui->after_reset) {
		undo_now(ui);
		return;
	}
	if (!ui->test_choice.empty()) {
		if (ui->test_choice == "undo-reset")
			undo_now(ui);
		return;
	}
	wb::GObjectPtr<GtkAlertDialog> dialog(gtk_alert_dialog_new("%s",
			_("Undo the reset and what you changed since?")));
	gtk_alert_dialog_set_detail(dialog.get(), _("The areas that were reset go back to how "
			"they were before it. Changes made to them since are lost."));
	const char *buttons[] = {_("Cancel"), _("Undo Reset"), nullptr};
	gtk_alert_dialog_set_buttons(dialog.get(), buttons);
	gtk_alert_dialog_set_cancel_button(dialog.get(), 0);
	gtk_alert_dialog_set_default_button(dialog.get(), 0);
	gtk_alert_dialog_choose(dialog.get(), ui->window, nullptr,
			[](GObject *source, GAsyncResult *result, gpointer data) {
		if (gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source), result, nullptr) == 1)
			undo_now(static_cast<Ui *>(data));
	}, ui);
}

}  // namespace

void forget_reset(Ui *ui) {
	ui->undo_reset = nullptr;
	ui->after_reset.clear();
	if (ui->undo_reset_button != nullptr)
		gtk_widget_set_visible(ui->undo_reset_button, FALSE);
}

GtkWidget *build_undo_reset_button(Ui *ui) {
	GtkWidget *b = gtk_button_new_with_label(_("Undo Reset"));
	gtk_widget_set_visible(b, FALSE);
	gtk_widget_set_tooltip_text(b, _("Everything as it was before Reset All to Defaults, "
			"changes not saved yet included"));
	g_signal_connect(b, "clicked", G_CALLBACK(on_undo_reset), ui);
	ui->undo_reset_button = b;
	return b;
}

void on_reset_all(GtkButton *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	if (open_dialog != nullptr || !ui->loaded)
		return;
	auto *d = new Dialog{ui, areas(ui), {}};
	open_dialog = d;
	const bool any = !d->areas.empty();
	d->window = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(d->window), _("Reset All to Defaults"));
	gtk_window_set_transient_for(GTK_WINDOW(d->window), ui->window);
	gtk_window_set_modal(GTK_WINDOW(d->window), TRUE);
	gtk_window_set_resizable(GTK_WINDOW(d->window), FALSE);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_top(box, 18);
	gtk_widget_set_margin_bottom(box, 18);
	gtk_widget_set_margin_start(box, 18);
	gtk_widget_set_margin_end(box, 18);
	GtkWidget *heading = wrapped(any ? _("These go back to Waybox's defaults")
			: _("Everything is at its default already"), false);
	gtk_widget_add_css_class(heading, "title-4");
	gtk_box_append(GTK_BOX(box), heading);
	if (any) {
		gtk_box_append(GTK_BOX(box), wrapped(_("Nothing is written until Save & Apply. Until "
				"then, Undo Reset brings back what's here now, with your changes not saved yet; "
				"after it, History does."), true));
		GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		gtk_widget_add_css_class(list, "wb-providers");
		for (const Area &a : d->areas) {
			GtkWidget *check = gtk_check_button_new();
			GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
			GtkWidget *title = wrapped(a.title.c_str(), false);
			gtk_widget_add_css_class(title, "heading");
			gtk_box_append(GTK_BOX(text), title);
			gtk_box_append(GTK_BOX(text), wrapped(a.what.c_str(), true));
			gtk_widget_set_margin_start(text, 6);
			gtk_check_button_set_child(GTK_CHECK_BUTTON(check), text);
			gtk_check_button_set_active(GTK_CHECK_BUTTON(check), TRUE);
			gtk_widget_add_css_class(check, "wb-area");
			g_signal_connect(check, "toggled", G_CALLBACK(on_check), d);
			d->checks.push_back(check);
			gtk_box_append(GTK_BOX(list), check);
		}
		/* As tall as its areas, up to what a small screen holds. */
		GtkWidget *scroll = gtk_scrolled_window_new();
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
				GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 420);
		gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(scroll), FALSE);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
		gtk_box_append(GTK_BOX(box), scroll);
	}
	GtkWidget *rest = wrapped(_("Never reset: the autostart script and desktop autostart "
			"entries, programs' own settings pages, and assistants."), true);
	gtk_widget_add_css_class(rest, "caption");
	gtk_box_append(GTK_BOX(box), rest);

	if (std::string missing = without_defaults(); !missing.empty()) {
		GtkWidget *l = wrapped(wb::printf_string(_("Can't be reset, as their defaults can't be "
				"read: %s."), missing.c_str()).c_str(), true);
		gtk_widget_add_css_class(l, "caption");
		gtk_box_append(GTK_BOX(box), l);
	}

	GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(buttons, GTK_ALIGN_END);
	GtkWidget *cancel = gtk_button_new_with_mnemonic(any ? _("_Cancel") : _("_Close"));
	g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), d->window);
	gtk_box_append(GTK_BOX(buttons), cancel);
	if (any) {
		d->go = gtk_button_new_with_mnemonic(_("_Reset"));
		gtk_widget_add_css_class(d->go, "destructive-action");
		g_signal_connect(d->go, "clicked", G_CALLBACK(on_go), d);
		gtk_box_append(GTK_BOX(buttons), d->go);
	}
	gtk_box_append(GTK_BOX(box), buttons);
	gtk_window_set_child(GTK_WINDOW(d->window), box);
	close_on_escape(d->window);
	g_signal_connect(d->window, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer data) {
		open_dialog = nullptr;
		delete static_cast<Dialog *>(data);
	}), d);
	gtk_window_present(GTK_WINDOW(d->window));
	gtk_widget_grab_focus(cancel);
}

/* "reset-open", "reset-dump" -> "reset-dump:ID=WHAT|...|undo:shown",
 * "reset-check:ID" (toggled), "reset-go", "reset-undo". */
void reset_test_step(Ui *ui, const std::string &step) {
	if (step == "reset-open") {
		on_reset_all(nullptr, ui);
	} else if (step == "reset-dump") {
		std::string out;
		if (open_dialog != nullptr)
			for (size_t i = 0; i < open_dialog->areas.size(); ++i)
				out += std::string(open_dialog->areas[i].id) + (gtk_check_button_get_active(
						GTK_CHECK_BUTTON(open_dialog->checks[i])) ? "+" : "-") + "=" +
						open_dialog->areas[i].what + "|";
		else
			for (const Area &a : areas(ui))
				out += std::string(a.id) + "=" + a.what + "|";
		fprintf(stderr, "reset-dump:%s%s|undo:%s\n", out.c_str(),
				open_dialog != nullptr ? "open" : "closed",
				gtk_widget_get_visible(ui->undo_reset_button) ? "shown" : "hidden");
	} else if (step.starts_with("reset-check:") && open_dialog != nullptr) {
		for (size_t i = 0; i < open_dialog->areas.size(); ++i)
			if (step.substr(12) == open_dialog->areas[i].id)
				gtk_check_button_set_active(GTK_CHECK_BUTTON(open_dialog->checks[i]),
						!gtk_check_button_get_active(GTK_CHECK_BUTTON(open_dialog->checks[i])));
	} else if (step == "reset-go" && open_dialog != nullptr && open_dialog->go != nullptr) {
		g_signal_emit_by_name(open_dialog->go, "clicked");
	} else if (step == "reset-undo" && gtk_widget_get_visible(ui->undo_reset_button)) {
		g_signal_emit_by_name(ui->undo_reset_button, "clicked");
	}
}

}  // namespace wbconf
