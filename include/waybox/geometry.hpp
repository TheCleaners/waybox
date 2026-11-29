#ifndef WB_GEOMETRY_HPP
#define WB_GEOMETRY_HPP

#include <optional>
#include <string_view>

namespace wb {

/*
 * Small, wlroots-free geometry primitives for the usable-area / strut model.
 *
 * A Rect is an axis-aligned box (top-left origin). A Strut is a set of per-edge
 * reservations (e.g. the space a panel claims along an output edge). These are
 * deliberately independent of wlr_box so the geometry can be unit-tested in
 * isolation; call sites convert at the boundary.
 */

struct Rect {
	int x = 0;
	int y = 0;
	int width = 0;
	int height = 0;
};

struct Strut {
	int left = 0;
	int top = 0;
	int right = 0;
	int bottom = 0;
};

/* A client's size constraints (from xdg_toplevel). A zero max means unbounded
 * on that axis; a zero min means "no client minimum" (a 1px floor still
 * applies). */
struct SizeHints {
	int min_width = 0;
	int min_height = 0;
	int max_width = 0;
	int max_height = 0;
};

inline bool operator==(const Rect &a, const Rect &b) {
	return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}
inline bool operator!=(const Rect &a, const Rect &b) { return !(a == b); }

inline bool operator==(const Strut &a, const Strut &b) {
	return a.left == b.left && a.top == b.top && a.right == b.right &&
			a.bottom == b.bottom;
}

/* A rect with no area. */
bool empty(const Rect &r);

/* Shrink a rect inward by a strut, clamping the resulting size to >= 0. This is
 * how the usable area is derived from reserved edges (and how margins inset a
 * maximized window). */
Rect apply_strut(const Rect &area, const Strut &strut);

/* rc.xml's <margins> value: a whole number of pixels, 0 to kMaxMargin
 * (spaces around allowed); nullopt for anything else. */
constexpr int kMaxMargin = 10000;
std::optional<int> parse_margin(std::string_view text);

/* The strut that turns `outer` into `inner` (the inverse of apply_strut when
 * `inner` is contained in `outer`). Negative edges are clamped to 0. */
Strut strut_between(const Rect &outer, const Rect &inner);

/*
 * Move `box` so it does not overlap the reserved edges of `outer` — i.e. the
 * edges where `usable` is inset from `outer`. Edges with no reservation
 * (usable flush with outer) are left free, so a window can still be positioned
 * off-screen there. `box`, `outer` and `usable` must share a coordinate space.
 * Only the position is adjusted; the size is preserved.
 */
Rect constrain_to_usable(Rect box, const Rect &outer, const Rect &usable);

/*
 * Clamp the size of a rect being interactively resized to the client's size
 * hints, keeping the edges that are NOT being dragged anchored (so resizing the
 * left/top edge grows/shrinks away from the fixed right/bottom edge). A 1px
 * floor is always enforced; a max below the effective minimum is ignored.
 */
Rect clamp_resize(Rect box, bool resizing_left, bool resizing_top,
		const SizeHints &hints);

/*
 * Geometry for a window maximized horizontally and/or vertically within
 * `area` (the margin-inset usable region). Axes that are not maximized keep
 * their position and size from `restore` (the floating geometry), so toggling
 * one axis off returns that axis to where the window was.
 */
/* Which ways a window is maximized: both, one (Openbox's MaximizeHorz
 * and MaximizeVert), or neither. */
struct MaxAxes {
	bool horizontal = false;
	bool vertical = false;

	static constexpr MaxAxes both(bool on = true) { return {on, on}; }
	static constexpr MaxAxes none() { return {}; }
	constexpr bool any() const { return horizontal || vertical; }
	bool operator==(const MaxAxes &) const = default;
};

Rect maximize_within(const Rect &restore, const Rect &area, MaxAxes axes);

/*
 * Where an input method's candidate popup (`width` x `height`) goes: just
 * below the text cursor `cursor`, or above it when there is no room below,
 * then shifted to stay inside `output`. Returns the popup's box; all in
 * layout coordinates.
 */
Rect place_ime_popup(const Rect &cursor, int width, int height, const Rect &output);

}  // namespace wb

#endif /* WB_GEOMETRY_HPP */
