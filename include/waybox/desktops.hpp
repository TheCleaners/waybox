#ifndef WB_DESKTOPS_HPP
#define WB_DESKTOPS_HPP

#include <compare>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb {

/*
 * Virtual desktops (rc.xml <desktops>), the pure half: configuration and
 * resolving an action's <to> against the current state. Desktops are 0-based
 * here and 1-based in rc.xml, as in Openbox. The live switching (showing and
 * hiding windows, focus) is in xdg_shell.cpp.
 */

constexpr int kMaxDesktops = 64;

/* A desktop, as Waybox keeps it: its 0-based index. People count desktops
 * from 1 (rc.xml, the menu, IPC, Lua, agent tools); from_number() and
 * number() are the only ways across, so neither can be forgotten. */
struct DesktopIndex {
	int index = 0;
	/* Explicit: never from a bare number, not even inside braces. */
	constexpr DesktopIndex() = default;
	constexpr explicit DesktopIndex(int i) : index(i) {}
	static constexpr DesktopIndex from_number(int n) { return DesktopIndex{n - 1}; }
	constexpr int number() const { return index + 1; }
	/* Within a count of desktops. */
	constexpr bool below(int count) const { return index >= 0 && index < count; }
	auto operator<=>(const DesktopIndex &) const = default;
};

struct DesktopConfig {
	int number = 4;                  /* Openbox's default */
	std::vector<std::string> names;  /* optional; may be shorter than number */
	/* How long the desktop's name shows after switching, in ms; 0 = never
	 * (Openbox's <popupTime>, same default). */
	int popup_time_ms = 875;
	/* <perMonitor>yes</perMonitor> (a Waybox extension, #367): each
	 * monitor shows its own desktop; off (Openbox's), all show one. */
	bool per_monitor = false;
};

/* The desktop a GoToDesktop/SendToDesktop <to> names, given the current and
 * previously visited desktop and the desktop count. <to> is a
 * 1-based number, "current", "last", or a direction: "next"/"right" and
 * "previous"/"left" (desktops form one row, as in Openbox's default layout;
 * "up"/"down" therefore stay put). Directions wrap around the ends when
 * `wrap` is set. Returns std::nullopt for an unknown or out-of-range <to>. */
std::optional<DesktopIndex> desktop_target(std::string_view to, DesktopIndex current,
		DesktopIndex last, int count, bool wrap);

/* The display name of a desktop: its configured name, or "Desktop N". */
std::string desktop_name(const DesktopConfig &config, DesktopIndex desktop);

/* <popupTime> in ms: 0 (off) to 10 s; `fallback` when it isn't a number. */
int parse_popup_time(std::string_view text, int fallback);

/* A clamped desktop count from rc.xml's <number> text (1..kMaxDesktops). */
int parse_desktop_count(std::string_view text, int fallback);

}  // namespace wb

#endif /* WB_DESKTOPS_HPP */
