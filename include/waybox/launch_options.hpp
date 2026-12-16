#ifndef WB_LAUNCH_OPTIONS_HPP
#define WB_LAUNCH_OPTIONS_HPP

/*
 * Launch options (wbconf's page of that name, #605): extra arguments and
 * environment variables for an installed application, given through its
 * desktop entry so that every launcher uses them.
 *
 * Only the user's change is stored, by desktop-file id. It's applied
 * through $XDG_DATA_HOME/applications/<id>, which shadows the system's
 * entry: a copy of the highest-priority system entry, marked with its
 * source's path and hash (rebuilt when the source changes), or, for a file
 * of the user's own that wbconf didn't write, that file changed in place.
 * Each Exec (the entry's and every action's) gets the environment as a
 * leading "env VAR=value ..." and the arguments right after its program;
 * everything else in the line, field codes included, stays as it was.
 * Taking the options away takes out exactly that text.
 *
 * Pure (no files, no GUI); unit-tested in test/launch_options_test.cpp.
 */
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb::launch {

/* One application's options. */
struct Options {
	std::string args;  /* as typed: words split as a shell would */
	std::map<std::string, std::string> env;  /* by name: a fixed order */
	bool empty() const;
	bool operator==(const Options &) const = default;
};

/* The typed arguments as words: blanks separate them, '…' and "…" quote,
 * a backslash escapes the next character (in "…": only " \ $ `).
 * nullopt for an unterminated quote. */
std::optional<std::vector<std::string>> split_args(std::string_view typed);

/* A name env accepts: a letter or '_', then letters, digits and '_'. */
bool env_name_ok(std::string_view name);

/* Why the options can't be applied. */
struct Problem {
	enum class Kind { None, Quote, EnvName } kind = Kind::None;
	std::string detail;  /* EnvName: the name */
};
Problem options_problem(const Options &o);

/* One argument as an Exec key's value has it (the spec's quoting, then
 * its string escapes): bare when nothing in it is reserved, else in
 * double quotes; a '%' doubled either way (not a field code). */
std::string exec_word(std::string_view word);

/* An Exec value (as in the file) with the options; nullopt if it can't
 * be read (no program, an unterminated quote). Unchanged when it has
 * them already: a part already there isn't added again. For a Flatpak
 * (`flatpak`: its X-Flatpak app id) the arguments go right after the word
 * that is its app id, as flatpak run passes what follows to the app (so
 * before @@u %U @@); without such a word, after the program as for any. */
std::optional<std::string> exec_with(std::string_view exec, const Options &o,
		std::string_view flatpak = {});
/* Without them: each part taken out where it's found as exec_with puts it. */
std::string exec_without(std::string_view exec, const Options &o,
		std::string_view flatpak = {});
/* Whether a word after the program is `app_id` (a Flatpak's arguments
 * then reach the app). */
bool flatpak_runs_id(std::string_view exec, std::string_view app_id);
/* The Exec as a launcher reads it (string escapes undone), for showing. */
std::string exec_shown(std::string_view exec);

/* A desktop file's text with every Exec changed: [Desktop Entry]'s and
 * each [Desktop Action ...]'s (a Flatpak's by its own X-Flatpak). Lines
 * left alone stay byte for byte. */
std::string entry_with(std::string_view text, const Options &o);
std::string entry_without(std::string_view text, const Options &o);
/* [Desktop Entry]'s Exec value, raw ("" if none). */
std::string entry_exec(std::string_view text);
/* How many [Desktop Action ...] groups have an Exec. */
int entry_action_count(std::string_view text);

/* The keys a generated file is marked with, in [Desktop Entry]. */
inline constexpr const char *kSourceKey = "X-Waybox-Launch-Options-Source";
inline constexpr const char *kHashKey = "X-Waybox-Launch-Options-Source-Hash";
struct Marker {
	std::string source, hash;
};
/* A generated file's marker; nullopt for any other file. */
std::optional<Marker> marker(std::string_view text);
/* The override for `source_text` (read from `source_path`, hashing to
 * `source_hash`): the options applied, marked. */
std::string generate(std::string_view source_text, const std::string &source_path,
		const std::string &source_hash, const Options &o);

/* What's on disk for one desktop-file id. */
struct Files {
	std::optional<std::string> user;  /* the user's file, if any */
	std::string source_path;          /* the system's entry ("": none) */
	std::optional<std::string> source;
	std::string source_hash;          /* the source's ("sha256:...") */
};
/* How a file carries the options. */
enum class Mode { Generated, InPlace };
const char *mode_name(Mode m);  /* "generated", "in-place" */
std::optional<Mode> mode_from(std::string_view name);

/* What to do to the user's file. */
struct Step {
	enum class Kind { Nothing, Write, Delete } kind = Kind::Nothing;
	std::string text;  /* Write */
	std::optional<Mode> mode;  /* how the file carries them after (none: no file does) */
};
/* To have `want` in effect, `before` having been applied (nullopt:
 * nothing was). An empty `want` takes them away. A generated file is
 * rebuilt when its source moved, its hash changed or it lacks the
 * options, and deleted when they go (or its source has); the user's own
 * file has `before` taken out and `want` put in, as needed. */
Step plan(const Files &f, const std::optional<Options> &before, const Options &want);

/* The options as one line ("GDK_SCALE=2 --foo", "" for none). */
std::string summary(const Options &o);

/* ---- The store: $XDG_CONFIG_HOME/waybox/launch-options -------------- */

/* A group per desktop-file id:
 *   [firefox.desktop]
 *   Arguments=--ozone-platform=wayland
 *   Environment.GDK_SCALE=2
 *   Mode=generated
 */
struct Stored {
	Options options;
	std::optional<Mode> mode;  /* how they were last applied */
	bool operator==(const Stored &) const = default;
};
std::map<std::string, Stored> parse_store(std::string_view text);
/* `old` (the file as it is: comments kept) holding just `entries`. */
std::string store_text(std::string_view old, const std::map<std::string, Stored> &entries);

}  // namespace wb::launch

#endif
