#ifndef WB_PLACEMENT_HPP
#define WB_PLACEMENT_HPP

#include <optional>
#include <span>
#include <string_view>

#include "waybox/enum_names.hpp"
#include "waybox/geometry.hpp"

namespace wb {

/*
 * Initial window placement policies (where a newly-mapped window goes), mapped
 * onto Openbox's <placement><policy>. All of these are pure functions over
 * rectangles so they can be unit-tested without a compositor; the map handler
 * gathers the existing window rects and the cursor position and calls them.
 */
enum class PlacementPolicy {
	Smart,       /* minimise overlap with existing windows */
	Center,      /* centre of the placement area */
	UnderMouse,  /* centred on the pointer, clamped into the area */
};

template <>
struct EnumNames<PlacementPolicy> {
	static constexpr std::pair<PlacementPolicy, std::string_view> table[] = {
		{PlacementPolicy::Smart, "Smart"},
		{PlacementPolicy::Center, "Center"},
		{PlacementPolicy::Center, "Centre"},
		{PlacementPolicy::UnderMouse, "UnderMouse"},
	};
};
inline std::optional<PlacementPolicy> placement_policy_from_name(std::string_view name) { return enum_from_name<PlacementPolicy>(name); }

/*
 * Choose a top-left position for a width x height window inside `area` that
 * minimises overlap with `windows`. Candidate origins are the area's top-left
 * plus the right and bottom edges of existing windows; the top-left-most
 * lowest-overlap candidate that fits in the area wins. Falls back to the area's
 * top-left when nothing fits (window larger than the area).
 */
Rect place_smart(const Rect &area, int width, int height,
		std::span<const Rect> windows);

/* Centre a width x height window within `area`. */
Rect place_center(const Rect &area, int width, int height);

/* Agent UI (doc/agent-tools.md): beside the focused window, not over it:
 * to its right, else its left, else below, else above, `gap` apart and
 * inside `area`; where none fits, the area's corner farthest from it.
 * Centred when nothing has focus. */
Rect place_beside(const Rect &area, const std::optional<Rect> &focused, int width, int height,
		int gap = 8);

/* Place a width x height window centred on (cursor_x, cursor_y), clamped so it
 * stays within `area`. */
Rect place_under_mouse(const Rect &area, int width, int height,
		int cursor_x, int cursor_y);

/*
 * Snap a window being interactively moved so its edges align with the usable
 * `area`'s edges and with nearby `windows`' edges when they come within
 * `distance` pixels. Screen/usable edges always snap; another window snaps only
 * where it overlaps on the perpendicular axis (so you snap to an adjacent
 * window, not one across the screen). Only the position is changed; `distance`
 * <= 0 disables snapping (returns the window unchanged).
 */
Rect snap_move(Rect window, const Rect &area, std::span<const Rect> windows,
		int distance);

}  // namespace wb

#endif /* WB_PLACEMENT_HPP */
