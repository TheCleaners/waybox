/*
 * The hub's levels from the settings, kept current (settings.hpp).
 */
#include "settings.hpp"

#include <gio/gio.h>

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "agents.hpp"
#include "audit.hpp"
#include "compositor_link.hpp"
#include "hub_state.hpp"
#include "levels.hpp"
#include "tunables.hpp"

namespace wb::agent {

namespace {

void say(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
void say(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "waybox-agent-hub: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

constexpr guint kSettleMs = 250;  /* a file written in pieces: read once it settles */

struct Settings {
	Tunables t;
	Audit *audit = nullptr;
	bool watch = false;
	bool loaded = false;
	LevelSettings levels;
	std::string confirmed_path, user_path;
	GFileMonitor *monitor = nullptr;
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
	if (monitor != nullptr) {
		g_file_monitor_cancel(monitor);
		g_object_unref(monitor);
	}
}

std::unique_ptr<Settings> g;

std::string read_file(const std::string &path, bool *found = nullptr) {
	gchar *text = nullptr;
	gsize len = 0;
	bool ok = g_file_get_contents(path.c_str(), &text, &len, nullptr);
	if (found != nullptr)
		*found = ok;
	std::string s = ok ? std::string(text, len) : std::string();
	g_free(text);
	return s;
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
	gchar *d = g_compute_checksum_for_string(G_CHECKSUM_SHA256, all.c_str(), -1);
	std::string s = std::string("sha256:") + d;
	g_free(d);
	return s;
}

void write_confirmed() {
	std::string text = g->levels.confirmed_text();
	if (read_file(g->confirmed_path) == text)
		return;
	gchar *dir = g_path_get_dirname(g->confirmed_path.c_str());
	g_mkdir_with_parents(dir, 0700);
	g_free(dir);
	GError *err = nullptr;
	if (!g_file_set_contents_full(g->confirmed_path.c_str(), text.c_str(), -1,
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, &err)) {
		say("%s: %s", g->confirmed_path.c_str(), err->message);
		g_error_free(err);
	}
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
	std::vector<std::string> system;
	for (const char *const *d = g_get_system_config_dirs(); *d != nullptr; ++d)
		system.emplace_back(*d);
	for (auto it = system.rbegin(); it != system.rend(); ++it) {
		bool found = false;
		std::string text = read_file(*it + "/agents/tools/settings.ini", &found);
		if (found)
			next.apply(text, true, notes);
	}
	std::string on_disk = read_file(g->confirmed_path);
	next.set_confirmed(on_disk, notes);
	std::string before = g->levels.confirmed_text(), preset = g->levels.preset();
	/* (a missing file sets nothing: everything back to the defaults) */
	next.apply(read_file(g->user_path), false, notes);
	for (const std::string &n : notes)
		say("settings: %s", n.c_str());
	g->levels = std::move(next);
	agents_set_levels(g->levels);
	std::string after = g->levels.confirmed_text();
	/* The file lowered something: confirmed at once, and recorded. */
	static const std::string none = LevelSettings().confirmed_text();
	if (after != on_disk && !(on_disk.empty() && after == none))
		g->audit->write(json::Object{{"event", "settings"}, {"what", "lowered"}}, true);
	write_confirmed();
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
		gchar *name = g_file_get_basename(f);
		bool yes = g_strcmp0(name, "settings.ini") == 0;
		g_free(name);
		return yes;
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
	g->user_path = dir + "/settings.ini";
	g->confirmed_path = std::string(g_get_user_state_dir()) + "/agents/tools/confirmed.ini";
	load();
	if (!watch)
		return;
	g_mkdir_with_parents(dir.c_str(), 0700);
	GFile *d = g_file_new_for_path(dir.c_str());
	GError *err = nullptr;
	g->monitor = g_file_monitor_directory(d, G_FILE_MONITOR_WATCH_MOVES, nullptr, &err);
	g_object_unref(d);
	if (g->monitor == nullptr) {
		say("%s: not watched (%s): changes apply when the hub restarts", dir.c_str(), err->message);
		g_error_free(err);
		return;
	}
	g_signal_connect(g->monitor, "changed", G_CALLBACK(on_changed), nullptr);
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
