/*
 * The hub's levels from the settings, kept current (settings.hpp).
 */
#include "say.hpp"
#include "waybox/agent_settings_files.hpp"
#include "waybox/glib_ptr.hpp"
#include "settings.hpp"

#include <gio/gio.h>

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "agents.hpp"
#include "ask_hub.hpp"
#include "audit.hpp"
#include "compositor_link.hpp"
#include "hub_state.hpp"
#include "levels.hpp"
#include "tunables.hpp"
#include "ui_providers.hpp"

namespace wb::agent {

namespace {


constexpr guint kSettleMs = 250;  /* a file written in pieces: read once it settles */

struct Settings {
	Tunables t;
	Audit *audit = nullptr;
	bool watch = false;
	bool loaded = false;
	LevelSettings levels;
	std::string confirmed_path;
	std::string ignored;  /* why the user's file isn't read ("": it is) */
	wb::GObjectPtr<GFileMonitor> monitor;
	~Settings();
	guint settle = 0;
	/* The confirmation up: its id (0 while being asked), what it shows. */
	std::optional<uint32_t> pending;
	std::vector<Unconfirmed> shown;
	/* What the user said no to: not asked again until it changes. */
	std::vector<Unconfirmed> declined;
};

Settings::~Settings() {
	if (settle != 0)
		g_source_remove(settle);
	if (monitor)
		g_file_monitor_cancel(monitor.get());
}

std::unique_ptr<Settings> g;

std::string read_file(const std::string &path, bool *found = nullptr) {
	wb::GCharPtr text;
	gsize len = 0;
	bool ok = g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr);
	if (found != nullptr)
		*found = ok;
	return ok ? std::string(text.get(), len) : std::string();
}

json::Array keys_of(const std::vector<Unconfirmed> &us) {
	json::Array a;
	for (const Unconfirmed &u : us)
		a.push_back(json::Object{{"key", LevelSettings::shown_key(u.key)}, {"value", u.file_value},
				{"in_force", u.confirmed_value}});
	return a;
}

/* What the card shows, a line each: the key as the settings write it,
 * from what's in force to the file's value ("default": not set). */
std::vector<std::string> lines_of(const std::vector<Unconfirmed> &us) {
	std::vector<std::string> lines;
	for (const Unconfirmed &u : us)
		lines.push_back(LevelSettings::shown_key(u.key) + ": " +
				(u.confirmed_value.empty() ? "default" : u.confirmed_value) + " \u2192 " +
				(u.file_value.empty() ? "default" : u.file_value));
	return lines;
}

std::string digest_of(const std::vector<std::string> &lines) {
	std::string all;
	for (const std::string &l : lines)
		all += l + "\n";
	return std::string("sha256:") +
			wb::GCharPtr(g_compute_checksum_for_string(G_CHECKSUM_SHA256, all.c_str(), -1)).get();
}

void write_confirmed() {
	std::string text = g->levels.confirmed_text();
	if (read_file(g->confirmed_path) == text)
		return;
	g_mkdir_with_parents(wb::GCharPtr(g_path_get_dirname(g->confirmed_path.c_str())).get(), 0700);
	wb::GErrorPtr err;
	if (!g_file_set_contents_full(g->confirmed_path.c_str(), text.c_str(), -1,
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, wb::out_ptr(err)))
		say("{}: {}", g->confirmed_path.c_str(), err->message);
}

void ask_if_needed() {
	if (!g->watch || g->pending)
		return;
	const auto &un = g->levels.unconfirmed();
	if (un.empty() || un == g->declined)
		return;
	g->declined.clear();
	g->shown = un;
	std::vector<std::string> lines = lines_of(un);
	json::Array ls;
	for (const std::string &l : lines)
		ls.push_back(l);
	json::Object change{{"kind", "level"}, {"title", "Allow assistants more?"}, {"lines", ls},
			{"digest", digest_of(lines)},
			{"input_pause_ms", static_cast<double>(g->t.input_pause.count())}};
	g->pending = 0;
	compositor_confirm(change, [](uint32_t id) {
		if (!g)
			return;
		if (id == 0) {
			say("the compositor couldn't show the settings' confirmation: raises keep waiting");
			g->pending.reset();
			g->declined = g->shown;  /* (until the file changes) */
			return;
		}
		g->pending = id;
		g->audit->write(json::Object{{"event", "confirm"}, {"what", "settings"},
				{"question", static_cast<double>(id)}, {"keys", keys_of(g->shown)}});
	});
}

/* Read everything again; lowerings confirmed (written); agents told if
 * what's in force changed; raises asked about. */
void load() {
	LevelSettings next;
	std::vector<std::string> notes;
	const wb::AgentSettingsFiles files = wb::agent_settings_files();
	if (!files.note.empty())
		notes.push_back(files.note);
	if (files.ignored != g->ignored)
		say("settings: {}", files.ignored.empty() ? "the user's settings.ini is read again"
				: "the user's settings.ini is ignored: " + files.ignored);
	g->ignored = files.ignored;
	const bool managed = files.user.empty();
	AskSettings asks;
	UiChoice ui;
	ListSettings lists;
	for (auto it = files.system.rbegin(); it != files.system.rend(); ++it) {
		bool found = false;
		std::string text = read_file(*it, &found);
		if (found) {
			next.apply(text, true, notes);
			asks.apply(text, notes);
			ui.apply(text, notes);
			lists.apply(text, notes);
		}
	}
	/* (the user's file ignored: what they confirmed of it is, too, and
	 * stays on disk for when it counts again) */
	std::string on_disk = managed ? std::string() : read_file(g->confirmed_path);
	next.set_confirmed(on_disk, notes);
	std::string before = g->levels.confirmed_text(), preset = g->levels.preset();
	/* (a missing file sets nothing: everything back to the defaults) */
	std::string user_text = managed ? std::string() : read_file(files.user);
	next.apply(user_text, false, notes);
	/* (the asks: menu entries and how each starts; offering one raises
	 * nothing, the click is the consent) */
	asks.apply(user_text, notes);
	ask_hub_settings(std::move(asks));
	/* (what shows Agent UI: a choice, never a raise; turning off lowers) */
	ui.apply(user_text, notes);
	ui_set_choice(std::move(ui));
	/* (what each profile's agents are listed: listing grants nothing, the
	 * gateway reaching the same tools at the same levels) */
	lists.apply(user_text, notes);
	agents_set_list(std::move(lists));
	for (const std::string &n : notes)
		say("settings: {}", n.c_str());
	g->levels = std::move(next);
	agents_set_levels(g->levels);
	std::string after = g->levels.confirmed_text();
	/* The file lowered something: confirmed at once, and recorded. */
	static const std::string none = LevelSettings().confirmed_text();
	if (!managed) {
		if (after != on_disk && !(on_disk.empty() && after == none))
			g->audit->write(json::Object{{"event", "settings"}, {"what", "lowered"}}, true);
		write_confirmed();
	}
	if (g->loaded && (after != before || g->levels.preset() != preset))
		agents_tools_changed();
	g->loaded = true;
	ask_if_needed();
	hub_state_changed();
}

void on_changed(GFileMonitor *, GFile *file, GFile *other, GFileMonitorEvent ev, gpointer) {
	/* (the directory's: only the settings file, however it was written) */
	auto is_settings = [](GFile *f) {
		if (f == nullptr)
			return false;
		return g_strcmp0(wb::GCharPtr(g_file_get_basename(f)).get(), "settings.ini") == 0;
	};
	if (!is_settings(file) && !is_settings(other))
		return;
	if (ev == G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED)
		return;
	if (g->settle != 0)
		g_source_remove(g->settle);
	g->settle = g_timeout_add(kSettleMs, [](gpointer) -> gboolean {
		g->settle = 0;
		load();
		return G_SOURCE_REMOVE;
	}, nullptr);
}

}  // namespace

void settings_start(const Tunables &t, Audit *audit, bool watch) {
	settings_stop();
	g = std::make_unique<Settings>();
	g->t = t;
	g->audit = audit;
	g->watch = watch;
	std::string dir = std::string(g_get_user_config_dir()) + "/agents/tools";
	g->confirmed_path = std::string(g_get_user_state_dir()) + "/agents/tools/confirmed.ini";
	load();
	if (!watch)
		return;
	g_mkdir_with_parents(dir.c_str(), 0700);
	wb::GObjectPtr<GFile> d(g_file_new_for_path(dir.c_str()));
	wb::GErrorPtr err;
	g->monitor.reset(g_file_monitor_directory(d.get(), G_FILE_MONITOR_WATCH_MOVES, nullptr,
			wb::out_ptr(err)));
	if (!g->monitor) {
		say("{}: not watched ({}): changes apply when the hub restarts", dir.c_str(), err->message);
		return;
	}
	g_signal_connect(g->monitor.get(), "changed", G_CALLBACK(on_changed), nullptr);
}

void settings_stop() {
	g.reset();  /* (the watch and a pending read go with it) */
}

json::Array settings_unconfirmed_state() {
	json::Array out;
	if (!g)
		return out;
	for (const Unconfirmed &u : g->levels.unconfirmed())
		out.push_back(json::Object{{"key", LevelSettings::shown_key(u.key)},
				{"file", u.file_value}, {"confirmed", u.confirmed_value}});
	return out;
}

std::string settings_ignored() {
	if (!g)
		return {};
	/* (as the files are now: the system's aren't watched) */
	if (wb::agent_settings_files().ignored != g->ignored)
		load();
	return g->ignored;
}

bool settings_propose() {
	if (!g || g->levels.unconfirmed().empty())
		return false;
	g->declined.clear();  /* (asked again: what was kept as is, too) */
	ask_if_needed();
	return true;
}

void settings_stopped() {
	if (!g || !g->pending)
		return;
	g->pending.reset();
	g->declined = std::exchange(g->shown, {});
}

void settings_reload() {
	if (g)
		load();
}

void settings_confirmed(uint32_t id, bool yes, const std::string &closed) {
	if (!g || !g->pending || *g->pending != id)
		return;
	g->pending.reset();
	std::vector<Unconfirmed> shown = std::exchange(g->shown, {});
	if (!closed.empty()) {
		/* (the compositor closed it: the screen locked; asked again later) */
		g->audit->write(json::Object{{"event", "confirm"}, {"what", "closed"}, {"why", closed},
				{"question", static_cast<double>(id)}});
		return;
	}
	if (!yes) {
		g->declined = shown;
		g->audit->write(json::Object{{"event", "settings"}, {"what", "kept"},
				{"question", static_cast<double>(id)}, {"keys", keys_of(shown)}}, true);
		say("settings: the raises were kept waiting (not asked again until the file changes)");
		return;
	}
	if (!settings_ignored().empty()) {
		/* (the system's settings changed under the card) */
		g->audit->write(json::Object{{"event", "confirm"}, {"what", "closed"}, {"why", "managed"},
				{"question", static_cast<double>(id)}});
		return;
	}
	/* Exactly what was shown, then the file looked at again. */
	if (!g->levels.confirm(shown)) {
		say("settings: the confirmation no longer applies (the confirmed values changed): asked again");
		load();
		return;
	}
	g->audit->write(json::Object{{"event", "settings"}, {"what", "raised"},
			{"question", static_cast<double>(id)}, {"keys", keys_of(shown)}}, true);
	write_confirmed();
	agents_set_levels(g->levels);
	agents_tools_changed();
	load();
}

}  // namespace wb::agent
