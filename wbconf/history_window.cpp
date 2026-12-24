/*
 * History (#243): the saves kept, the newest first, each with what it
 * changed (open a row) and Undo. An undo is a save of its own, listed and
 * undoable like any other. A file that isn't as the save left it is named
 * and asked about, never written over in silence; a failed undo says what
 * went wrong and leaves every file as it was.
 *
 * What's kept, and the undoing itself: waybox/config_history.cpp.
 */
#include "wbconf_ui.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "waybox/glib_ptr.hpp"

namespace wbconf {

namespace H = wb::history;
using State = H::History::State;

namespace {

const size_t kWordsShown = 40;  /* a row's changes listed, at most */
const int kValueChars = 34;

struct Window {
	Ui *ui = nullptr;
	GtkWidget *window = nullptr, *body = nullptr, *note = nullptr, *scroll = nullptr;
	std::vector<H::Save> saves;
	std::vector<GtkWidget *> undo_buttons, details, arrows;  /* by save; nullptr: no Undo */
	std::string said;  /* the note, for tests */
};

Window *open_window = nullptr;

GtkWidget *label(const std::string &text, const char *css = nullptr) {
	GtkWidget *l = gtk_label_new(text.c_str());
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
	if (css != nullptr)
		gtk_widget_add_css_class(l, css);
	return l;
}

GtkWidget *wrapped(const std::string &text, const char *css = nullptr) {
	GtkWidget *l = label(text, css);
	gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_NONE);
	gtk_label_set_wrap(GTK_LABEL(l), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
	return l;
}

/* "~/.config/waybox/rc.xml"; a GSettings key as it is. */
std::string shown_name(const H::Item &i) {
	return i.kind == H::Item::Kind::File ? wb::tilde(i.name, home_dir())
			: i.name.substr(i.name.find(' ') + 1);
}

/* "Today, 14:32"; "Yesterday, 09:10"; "3 Dec 2026, 18:00". */
std::string when(int64_t time) {
	std::unique_ptr<GDateTime, decltype(&g_date_time_unref)>
			at(g_date_time_new_from_unix_local(time), g_date_time_unref),
			now(g_date_time_new_now_local(), g_date_time_unref),
			before(g_date_time_add_days(now.get(), -1), g_date_time_unref);
	if (!at)
		return {};
	auto same_day = [&at](GDateTime *d) {
		return g_date_time_get_year(at.get()) == g_date_time_get_year(d) &&
				g_date_time_get_day_of_year(at.get()) == g_date_time_get_day_of_year(d);
	};
	/* TRANSLATORS: strftime formats, for when settings were saved. */
	const char *format = same_day(now.get()) ? _("Today, %H:%M")
			: same_day(before.get()) ? _("Yesterday, %H:%M") : _("%-e %b %Y, %H:%M");
	wb::GCharPtr text(g_date_time_format(at.get(), format));
	return text ? text.get() : "";
}

/* What a save changed, in a line: its settings' names, else its files'. */
std::string names_of(const H::Save &s) {
	std::vector<std::string> names;
	auto add = [&names](std::string n) {
		if (std::ranges::find(names, n) == names.end())
			names.push_back(std::move(n));
	};
	const std::string sep = " \xE2\x80\xBA ";
	for (const wb::ChangeItem &w : s.words) {
		size_t at = w.where.rfind(sep);
		add(wb::one_line(at == std::string::npos ? w.where : w.where.substr(at + sep.size()), 40));
	}
	if (names.empty())
		for (const H::Item &i : s.items)
			add(i.kind == H::Item::Kind::File ? fs::path(i.name).filename().string()
					: shown_name(i));
	std::string out;
	size_t shown = names.size() > 3 ? 2 : names.size();
	for (size_t i = 0; i < shown; ++i)
		out += (out.empty() ? "" : ", ") + names[i];
	if (shown < names.size())
		out = wb::printf_string(_("%s and %zu more"), out.c_str(), names.size() - shown);
	return out;
}

std::string title_of(const std::vector<H::Save> &all, const H::Save &s) {
	if (s.kind == H::Save::Kind::Reverted)
		return _("Previous monitor settings put back");
	if (s.kind != H::Save::Kind::Undone)
		return names_of(s);
	/* An undo undone is a redo; that undone, an undo again. */
	bool redo = false;
	for (auto it = std::ranges::find(all, s.undoes, &H::Save::id);
			it != all.end() && it->kind == H::Save::Kind::Undone;
			it = std::ranges::find(all, it->undoes, &H::Save::id))
		redo = !redo;
	const char *format = redo ? (s.partial ? _("Partly redone: %s") : _("Redone: %s"))
			: (s.partial ? _("Partly undone: %s") : _("Undone: %s"));
	return wb::printf_string(format, names_of(s).c_str());
}

void refill(Window *w);

/* A note over the list: what came of an undo, or why none can be now. */
void say(Window *w, const std::string &text, bool problem) {
	while (GtkWidget *c = gtk_widget_get_first_child(w->note))
		gtk_box_remove(GTK_BOX(w->note), c);
	w->said = text;
	gtk_widget_set_visible(w->note, !text.empty());
	gtk_widget_remove_css_class(w->note, problem ? "wb-changed" : "wb-problem");
	gtk_widget_add_css_class(w->note, problem ? "wb-problem" : "wb-changed");
	GtkWidget *icon = gtk_image_new_from_icon_name(problem ? "dialog-warning-symbolic"
			: "dialog-information-symbolic");
	if (problem)
		gtk_widget_add_css_class(icon, "wb-problem-icon");
	gtk_widget_set_valign(icon, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(w->note), icon);
	GtkWidget *l = wrapped(text);
	gtk_label_set_selectable(GTK_LABEL(l), TRUE);
	gtk_widget_set_can_focus(l, FALSE);
	gtk_widget_set_hexpand(l, TRUE);
	gtk_box_append(GTK_BOX(w->note), l);
}

std::string joined(const std::vector<std::string> &v) {
	std::string out;
	for (const std::string &s : v)
		out += (out.empty() ? "" : ", ") + s;
	return out;
}

/* What was put back, short: files' names, and GSettings keys as one. */
std::vector<std::string> short_names(const std::vector<std::string> &names) {
	std::vector<std::string> out;
	for (const std::string &n : names) {
		std::string name = n.starts_with('/') ? fs::path(n).filename().string()
				: std::string(_("GTK's settings"));
		if (std::ranges::find(out, name) == out.end())
			out.push_back(std::move(name));
	}
	return out;
}

/* An error with its paths as ~/... */
std::string with_tildes(std::string text) {
	const std::string home = home_dir() + "/";
	for (size_t at = 0; home.size() > 1 && (at = text.find(home, at)) != std::string::npos; ++at)
		text.replace(at, home.size(), "~/");
	return text;
}

void do_undo(Window *w, const H::Save &save, const std::vector<H::History::Planned> &plan,
		bool replace) {
	H::History::Result r = save_history().undo(save, plan, replace);
	if (!r.ok && r.stuck.empty()) {
		say(w, wb::printf_string(_("Not undone, and nothing was changed. %s"),
				with_tildes(r.error).c_str()),
				true);
		return;
	}
	/* The editors show the files as they are now, and Waybox reads them. */
	std::vector<std::string> targets;
	for (const H::History::Planned &p : plan)
		if (std::ranges::find(r.ok ? r.done : r.stuck, p.item.name) !=
				(r.ok ? r.done : r.stuck).end())
			targets.push_back(p.item.target);
	std::string unread = reload_editors(w->ui, targets);
	ReloadResult reload = reload_waybox();
	refill(w);
	if (!r.ok) {
		say(w, wb::printf_string(_("Undone only in part. %s. These were put back and couldn't be "
				"returned to how they were: %s. Undo the newest entry to do that."),
				with_tildes(r.error).c_str(), joined(short_names(r.stuck)).c_str()), true);
		return;
	}
	std::string text = wb::printf_string(_("Undone. As they were before that save: %s."),
			joined(short_names(r.done)).c_str());
	if (reload.kind == ReloadResult::Refused)
		text += std::string(" ") + _("Waybox kept its current settings: ") + reload.error;
	if (!unread.empty())
		text += " " + unread;
	say(w, text, reload.kind == ReloadResult::Refused || !unread.empty());
}

std::string why(const H::History::Planned &p) {
	switch (p.state) {
	case State::Later: return _("changed by a later save");
	case State::Outside: return _("changed outside wbconf since");
	case State::Unknown: return _("the save was cut short, so it may have changed since");
	case State::Moved: return _("its link leads elsewhere now");
	case State::Unreadable: return p.now.error;
	case State::Ready: case State::AlreadyBack: break;
	}
	return {};
}

struct Question {
	Window *w;
	H::Save save;
	std::vector<H::History::Planned> plan;
	bool rest;  /* it has files to undo without replacing any */
};

void ask_undo(Window *w, const std::string &id) {
	auto it = std::ranges::find(w->saves, id, &H::Save::id);
	if (it == w->saves.end() || !unsaved_changes(w->ui).empty())
		return;
	auto plan = save_history().plan(*it);
	std::string conflicts, blocked;
	bool ready = false;
	for (const H::History::Planned &p : plan) {
		if (p.conflict() || p.blocked())
			(p.conflict() ? conflicts : blocked) += shown_name(p.item) + ": " + why(p) + "\n";
		ready = ready || p.state == State::Ready;
	}
	if (conflicts.empty() && blocked.empty()) {
		if (ready)
			do_undo(w, *it, plan, false);
		else
			say(w, _("Nothing to undo: the files are as they were before that save."), false);
		return;
	}
	if (conflicts.empty() && !ready) {
		say(w, wb::printf_string(_("Can't be undone. %s"), blocked.c_str()), true);
		return;
	}
	if (const std::string &t = w->ui->test_choice; t.starts_with("undo-")) {
		fprintf(stderr, "history-asked:%s\n", wb::one_line(conflicts + blocked, 400).c_str());
		if (t != "undo-cancel" && (t == "undo-replace" || ready))
			do_undo(w, *it, plan, t == "undo-replace");
		return;
	}
	std::string detail = conflicts + blocked;
	if (!conflicts.empty())
		detail += std::string("\n") + _("Replacing puts back what was there before that save. What's "
				"there now goes into the history, so that can be undone too.");
	else
		detail += std::string("\n") + _("The other files can be undone.");
	wb::GObjectPtr<GtkAlertDialog> dialog(gtk_alert_dialog_new("%s", conflicts.empty()
			? _("Some of this save can't be undone") : _("Changed since that save")));
	gtk_alert_dialog_set_detail(dialog.get(), detail.c_str());
	std::vector<const char *> buttons{_("Cancel")};
	if (ready)
		buttons.push_back(_("Undo the Rest"));
	if (!conflicts.empty())
		buttons.push_back(_("Replace"));
	buttons.push_back(nullptr);
	gtk_alert_dialog_set_buttons(dialog.get(), buttons.data());
	gtk_alert_dialog_set_cancel_button(dialog.get(), 0);
	gtk_alert_dialog_set_default_button(dialog.get(), 0);
	auto *q = new Question{w, *it, std::move(plan), ready};
	gtk_alert_dialog_choose(dialog.get(), GTK_WINDOW(w->window), nullptr,
			[](GObject *source, GAsyncResult *result, gpointer data) {
		std::unique_ptr<Question> q(static_cast<Question *>(data));
		int b = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(source), result, nullptr);
		if (b >= 1 && open_window == q->w)
			do_undo(q->w, q->save, q->plan, !(q->rest && b == 1));
	}, q);
}

void toggle(Window *w, size_t i) {
	if (i >= w->details.size())
		return;
	bool open = !gtk_revealer_get_reveal_child(GTK_REVEALER(w->details[i]));
	gtk_revealer_set_reveal_child(GTK_REVEALER(w->details[i]), open);
	gtk_image_set_from_icon_name(GTK_IMAGE(w->arrows[i]), open ? "pan-down-symbolic"
			: "pan-end-symbolic");
}

GtkWidget *details_of(const H::Save &s) {
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_set_margin_start(box, 24);
	gtk_widget_set_margin_top(box, 6);
	for (size_t i = 0; i < s.words.size() && i < kWordsShown; ++i) {
		std::string values = wb::change_values(s.words[i], kValueChars);
		GtkWidget *l = label(wb::one_line(s.words[i].where, 80));
		gtk_box_append(GTK_BOX(box), l);
		if (!values.empty()) {
			GtkWidget *v = label(values, "dim-label");
			gtk_widget_set_margin_bottom(v, 2);
			gtk_box_append(GTK_BOX(box), v);
		}
	}
	if (s.words.size() > kWordsShown)
		gtk_box_append(GTK_BOX(box), label(wb::printf_string(_("and %zu more"),
				s.words.size() - kWordsShown), "dim-label"));
	bool gtk = false;
	for (const H::Item &i : s.items) {
		if (i.kind == H::Item::Kind::Setting && std::exchange(gtk, true))
			continue;  /* its keys, one line */
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		const bool file = i.kind == H::Item::Kind::File;
		std::string text = file ? shown_name(i) : std::string(_("GTK's settings (GSettings)"));
		if (file && !i.before)
			text += std::string(" (") + _("made by this save") + ")";
		else if (file && s.finished && !i.after)
			text += std::string(" (") + _("removed by this save") + ")";
		GtkWidget *name = label(text, "wb-path");
		gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
		gtk_widget_set_hexpand(name, TRUE);
		gtk_box_append(GTK_BOX(line), name);
		if (file && s.finished) {
			GtkWidget *b = gtk_button_new_with_label(_("View Changes"));
			gtk_widget_add_css_class(b, "flat");
			auto *item = new H::Item(i);
			g_object_set_data_full(G_OBJECT(b), "wb-item", item, [](gpointer d) {
				delete static_cast<H::Item *>(d);
			});
			g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
				auto *i = static_cast<H::Item *>(d);
				auto text = [](const std::optional<H::Content> &c) {
					return c ? std::optional(c->text) : std::nullopt;
				};
				if (open_window != nullptr)
					show_file_change(GTK_WINDOW(open_window->window), i->name, text(i->before),
							text(i->after));
			}), item);
			gtk_box_append(GTK_BOX(line), b);
		}
		gtk_box_append(GTK_BOX(box), line);
	}
	return box;
}

GtkWidget *row_of(Window *w, const H::Save &s, bool can_undo) {
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *arrow = gtk_image_new_from_icon_name("pan-end-symbolic");
	gtk_box_append(GTK_BOX(line), arrow);
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_box_append(GTK_BOX(text), label(title_of(w->saves, s), "heading"));
	std::string sub = when(s.time);
	if (!s.words.empty())
		sub += " · " + wb::printf_string(ngettext("%zu change", "%zu changes", s.words.size()),
				s.words.size());
	if (!s.finished)
		sub += std::string(" · ") + _("cut short");
	gtk_box_append(GTK_BOX(text), label(sub, "dim-label"));
	gtk_box_append(GTK_BOX(line), text);
	GtkWidget *undo = nullptr;
	if (H::History::undone(w->saves, s.id)) {
		GtkWidget *done = label(_("Undone"), "dim-label");
		gtk_widget_set_margin_end(done, 10);
		gtk_box_append(GTK_BOX(line), done);
	} else {
		undo = gtk_button_new_with_label(_("Undo"));
		gtk_widget_set_valign(undo, GTK_ALIGN_CENTER);
		gtk_widget_set_sensitive(undo, can_undo);
		gtk_widget_set_tooltip_text(undo, _("Undo this save: its files as they were before it"));
		g_object_set_data_full(G_OBJECT(undo), "wb-id", g_strdup(s.id.c_str()), g_free);
		g_signal_connect(undo, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
			ask_undo(static_cast<Window *>(d), std::string(static_cast<const char *>(
					g_object_get_data(G_OBJECT(b), "wb-id"))));
		}), w);
		gtk_box_append(GTK_BOX(line), undo);
	}
	gtk_box_append(GTK_BOX(row), line);
	GtkWidget *details = gtk_revealer_new();
	gtk_revealer_set_child(GTK_REVEALER(details), details_of(s));
	gtk_box_append(GTK_BOX(row), details);
	w->undo_buttons.push_back(undo);
	w->details.push_back(details);
	w->arrows.push_back(arrow);
	return row;
}

/* The list as the history is now. */
void refill(Window *w) {
	w->saves = save_history().list();
	w->undo_buttons.clear();
	w->details.clear();
	w->arrows.clear();
	while (GtkWidget *c = gtk_widget_get_first_child(w->body))
		gtk_box_remove(GTK_BOX(w->body), c);
	w->scroll = nullptr;
	if (w->saves.empty()) {
		GtkWidget *empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		gtk_widget_set_valign(empty, GTK_ALIGN_CENTER);
		gtk_widget_set_vexpand(empty, TRUE);
		GtkWidget *icon = gtk_image_new_from_icon_name("document-open-recent-symbolic");
		gtk_image_set_pixel_size(GTK_IMAGE(icon), 48);
		gtk_widget_add_css_class(icon, "dim-label");
		gtk_box_append(GTK_BOX(empty), icon);
		GtkWidget *title = label(_("No saves yet"), "title-4");
		gtk_label_set_xalign(GTK_LABEL(title), 0.5);
		gtk_box_append(GTK_BOX(empty), title);
		GtkWidget *text = wrapped(_("From now on each Save & Apply is listed here, with what it "
				"changed, and can be undone."), "dim-label");
		gtk_label_set_justify(GTK_LABEL(text), GTK_JUSTIFY_CENTER);
		gtk_label_set_xalign(GTK_LABEL(text), 0.5);
		gtk_label_set_max_width_chars(GTK_LABEL(text), 44);
		gtk_box_append(GTK_BOX(empty), text);
		gtk_box_append(GTK_BOX(w->body), empty);
		return;
	}
	bool can_undo = unsaved_changes(w->ui).empty();
	GtkWidget *list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "wb-providers");
	gtk_widget_set_valign(list, GTK_ALIGN_START);
	for (const H::Save &s : w->saves)
		gtk_list_box_append(GTK_LIST_BOX(list), row_of(w, s, can_undo));
	g_signal_connect(list, "row-activated", G_CALLBACK(+[](GtkListBox *, GtkListBoxRow *row,
			gpointer d) {
		toggle(static_cast<Window *>(d), static_cast<size_t>(gtk_list_box_row_get_index(row)));
	}), w);
	w->scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(w->scroll), GTK_POLICY_NEVER,
			GTK_POLICY_AUTOMATIC);
	gtk_widget_set_vexpand(w->scroll, TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(w->scroll), list);
	gtk_box_append(GTK_BOX(w->body), w->scroll);
	GtkWidget *foot = wrapped(wb::printf_string(_("The last %zu saves are kept, in %s: only you "
			"can read them."), H::Limits{}.max_saves,
			wb::tilde(save_history().folder(), home_dir()).c_str()), "dim-label");
	gtk_widget_add_css_class(foot, "caption");
	gtk_box_append(GTK_BOX(w->body), foot);
}

}  // namespace

void on_history(GtkButton *, gpointer data) {
	auto *ui = static_cast<Ui *>(data);
	if (open_window != nullptr)
		return;
	auto *w = new Window;
	w->ui = ui;
	open_window = w;
	w->window = gtk_window_new();
	gtk_window_set_title(GTK_WINDOW(w->window), _("History"));
	gtk_window_set_transient_for(GTK_WINDOW(w->window), ui->window);
	gtk_window_set_modal(GTK_WINDOW(w->window), TRUE);
	gtk_window_set_default_size(GTK_WINDOW(w->window), 600, 520);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	w->note = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_visible(w->note, FALSE);
	gtk_box_append(GTK_BOX(box), w->note);
	w->body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_box_append(GTK_BOX(box), w->body);
	gtk_window_set_child(GTK_WINDOW(w->window), box);
	refill(w);
	if (!w->saves.empty() && !unsaved_changes(ui).empty())
		say(w, _("There are changes not saved yet. Save them, or drop them with Reload from "
				"rc.xml, before undoing a save."), false);
	close_on_escape(w->window);
	g_signal_connect(w->window, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
		open_window = nullptr;
		delete static_cast<Window *>(d);
	}), w);
	gtk_window_present(GTK_WINDOW(w->window));
}

/* "history-open", "history-close", "history-row:N", "history-undo:N",
 * "history-view:N" (its first file's changes), "history" ->
 * "history-dump:N|TITLE;undo|...|note=TEXT". */
void history_test_step(Ui *ui, const std::string &step) {
	size_t colon = step.find(':');
	std::string verb = step.substr(0, colon);
	size_t n = colon == std::string::npos ? 0
			: static_cast<size_t>(atoi(step.c_str() + colon + 1));
	if (verb == "history-open") {
		on_history(nullptr, ui);
	} else if (verb == "history") {
		std::string out;
		std::vector<H::Save> saves = save_history().list();
		for (size_t i = 0; i < saves.size(); ++i) {
			bool button = open_window != nullptr && i < open_window->undo_buttons.size() &&
					open_window->undo_buttons[i] != nullptr;
			out += "|" + title_of(saves, saves[i]) + ";" + (!button ? "-"
					: gtk_widget_get_sensitive(open_window->undo_buttons[i]) ? "undo" : "off");
		}
		fprintf(stderr, "history-dump:%zu%s|note=%s\n", saves.size(), out.c_str(),
				open_window != nullptr ? open_window->said.c_str() : "closed");
	} else if (open_window == nullptr) {
		return;
	} else if (verb == "history-close") {
		gtk_window_destroy(GTK_WINDOW(open_window->window));
	} else if (verb == "history-row") {
		toggle(open_window, n);
	} else if (verb == "history-undo" && n < open_window->undo_buttons.size()) {
		if (GtkWidget *b = open_window->undo_buttons[n]; b != nullptr && gtk_widget_get_sensitive(b))
			g_signal_emit_by_name(b, "clicked");
	} else if (verb == "history-view" && n < open_window->saves.size()) {
		const H::Item &i = open_window->saves[n].items.front();
		show_file_change(GTK_WINDOW(open_window->window), i.name,
				i.before ? std::optional(i.before->text) : std::nullopt,
				i.after ? std::optional(i.after->text) : std::nullopt);
	}
}

}  // namespace wbconf
