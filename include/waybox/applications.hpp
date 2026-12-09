#ifndef WB_APPLICATIONS_HPP
#define WB_APPLICATIONS_HPP

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "waybox/desktops.hpp"

namespace wb {

/*
 * Per-application rules (rc.xml <applications>). A rule matches a window by
 * glob patterns on its identifiers and, when it matches, overrides chosen
 * aspects of how the window is mapped (position/size/maximized/...). Matching
 * is pure and unit-tested; the overrides are applied in the map handler.
 *
 * Wayland xdg-shell exposes app_id and title (there is no X11 window role), so
 * Openbox's class/name both match against app_id and title matches the title.
 */

struct AppRule {
	/* How its patterns are read: globs ("*"/"?", the whole text; Openbox's),
	 * or, opt-in with match="regex" / "iregex", POSIX extended regular
	 * expressions as egrep reads them (anywhere in the text unless anchored
	 * with ^...$; iregex ignoring case). */
	enum class Patterns { Glob, Regex, IRegex };
	Patterns patterns = Patterns::Glob;
	/* The patterns; an empty pattern means "match anything". */
	std::string class_pattern;  /* vs app_id (Openbox class) */
	std::string name_pattern;   /* vs app_id (Openbox name) */
	std::string title_pattern;  /* vs title */
	std::string tag_pattern;    /* vs the window's tag (xdg-toplevel-tag) */

	/* Overrides; std::nullopt leaves that aspect to the default behaviour. */
	std::optional<bool> maximized;
	std::optional<bool> fullscreen;
	std::optional<bool> iconic;      /* start minimised */
	std::optional<bool> focus;       /* whether to focus on map */
	/* <private>: kept from assistants' captures (yes), or not even if the
	 * app's own desktop file asks (no): see private_windows.hpp. Unlike
	 * the rest, decided by the first rule that matches and says it. */
	std::optional<bool> keep_private;
	std::optional<bool> decor;       /* server-side decorations on/off */
	std::optional<int> layer;        /* <layer>: -1 below, 0 normal, 1 above */
	/* Desktop to open on, or kAllDesktops for every desktop. */
	static constexpr DesktopIndex kAllDesktops{-1};
	std::optional<DesktopIndex> desktop;
	std::optional<int> x;
	std::optional<int> y;
	/* Openbox's other ways to say where (when x / y isn't a plain number):
	 * "center", "N%" (of the monitor's width or height), "-N" (from the
	 * right or bottom edge), "-N%"; resolved by resolve_position. */
	std::string x_spec, y_spec;
	/* Which monitor it opens on: a number (1, the leftmost: counted left
	 * to right, then top to bottom), a monitor's name ("DP-1"; Waybox's,
	 * steady across replugs), "mouse" (the one with the pointer), "active"
	 * (the focused window's), "primary" (the first). */
	std::string monitor;
	std::optional<int> width;
	std::optional<int> height;
	bool operator==(const AppRule &) const = default;
};

/* A rule in words, for wbconf's list: what it does, each its own phrase
 * ("Full screen", "On desktop 2", "900 × 600", "At 200, 120"), in a fixed
 * order; empty when it sets nothing. */
std::vector<std::string> app_rule_effects(const AppRule &rule);

/* A position as Openbox writes one, for a window `window` long in an area
 * starting at `start`, `size` long: "N" (from the start), "-N" (its far
 * edge N from the area's end), "center", "N%" / "-N%" (N percent of the
 * area); nullopt for anything else. */
std::optional<int> resolve_position(std::string_view spec, int start, int size, int window);
/* Whether `spec` is one of those. */
bool position_spec_ok(std::string_view spec);

/* A box w × h placed by ShowMenu's <position><x>/<y> (those forms) in an
 * area, kept inside it: its top-left; nullopt if either isn't one. */
struct PlacedAt {
	int x = 0, y = 0;
};
std::optional<PlacedAt> place_in_area(std::string_view x_spec, std::string_view y_spec, int w,
		int h, int area_x, int area_y, int area_w, int area_h);

/* A monitor, as rule_monitor sees it. */
struct MonitorPlace {
	std::string name;
	int x = 0, y = 0;
};
/* The monitor a rule's <monitor> number or name means, as an index into
 * `monitors`: a name exactly; a number counted left to right, then top to
 * bottom (as Openbox's monitors are; not the order they were plugged in);
 * "primary" the first so. nullopt for none (and for "mouse" / "active",
 * which are the caller's). */
std::optional<size_t> rule_monitor(const std::vector<MonitorPlace> &monitors,
		std::string_view spec);

/* For a regex rule, why a pattern doesn't compile ("title: unmatched
 * parentheses"); empty when they all do, and for globs. Such a pattern
 * never matches. */
std::string app_rule_pattern_error(const AppRule &rule);

/* Glob match supporting '*' (any run) and '?' (any one char). Case-sensitive. */
bool glob_match(std::string_view pattern, std::string_view text);

/* Whether every non-empty pattern of `rule` matches. */
bool app_rule_matches(const AppRule &rule, std::string_view app_id, std::string_view title,
		std::string_view tag = {});
/* The first rule whose every non-empty pattern matches, or nullptr. */
const AppRule *match_app_rule(const std::vector<AppRule> &rules,
		std::string_view app_id, std::string_view title, std::string_view tag = {});

}  // namespace wb

#endif /* WB_APPLICATIONS_HPP */
