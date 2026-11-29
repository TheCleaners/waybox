#include <limits>
#include "wb_test.hpp"

#include "waybox/geometry.hpp"

using wb::apply_strut;
using wb::constrain_to_usable;
using wb::Rect;
using wb::Strut;
using wb::strut_between;

WB_TEST(empty_detects_zero_area) {
	WB_CHECK(wb::empty(Rect{0, 0, 0, 10}));
	WB_CHECK(wb::empty(Rect{0, 0, 10, 0}));
	WB_CHECK(wb::empty(Rect{0, 0, -5, 10}));
	WB_CHECK(!wb::empty(Rect{0, 0, 1, 1}));
}

WB_TEST(apply_strut_insets_and_clamps) {
	Rect area{0, 0, 100, 100};
	/* a 30px top panel */
	WB_CHECK(apply_strut(area, Strut{0, 30, 0, 0}) == (Rect{0, 30, 100, 70}));
	/* margins on every edge */
	WB_CHECK(apply_strut(area, Strut{5, 10, 5, 10}) == (Rect{5, 10, 90, 80}));
	/* over-large strut clamps size to zero, never negative */
	Rect r = apply_strut(area, Strut{80, 0, 80, 0});
	WB_CHECK(r.width == 0);
	WB_CHECK(r.x == 80);
}

WB_TEST(apply_strut_respects_origin) {
	Rect area{200, 100, 50, 50};
	WB_CHECK(apply_strut(area, Strut{0, 20, 0, 0}) == (Rect{200, 120, 50, 30}));
}

WB_TEST(strut_between_is_inverse_of_apply) {
	Rect outer{0, 0, 100, 100};
	Strut s{5, 30, 7, 12};
	Rect inner = apply_strut(outer, s);
	WB_CHECK(strut_between(outer, inner) == s);
}

WB_TEST(strut_between_clamps_negative) {
	Rect outer{0, 0, 100, 100};
	/* inner larger than outer -> no negative reservations */
	Rect inner{-10, -10, 120, 120};
	WB_CHECK(strut_between(outer, inner) == (Strut{0, 0, 0, 0}));
}

WB_TEST(constrain_pushes_off_reserved_top_edge) {
	Rect outer{0, 0, 100, 100};
	Rect usable{0, 30, 100, 70};  /* top panel reserves 30px */
	/* a window above the panel is pushed down to the usable top */
	WB_CHECK(constrain_to_usable(Rect{10, 0, 40, 40}, outer, usable).y == 30);
	/* a window already below is untouched */
	WB_CHECK(constrain_to_usable(Rect{10, 50, 40, 40}, outer, usable).y == 50);
}

WB_TEST(constrain_leaves_free_edges_unconstrained) {
	Rect outer{0, 0, 100, 100};
	Rect usable{0, 30, 100, 70};  /* only the top edge is reserved */
	/* window dragged off the bottom (a free edge) stays put */
	Rect box{10, 90, 40, 40};
	Rect out = constrain_to_usable(box, outer, usable);
	WB_CHECK(out.y == 90);
	/* off the left (free) edge stays put too */
	WB_CHECK(constrain_to_usable(Rect{-20, 50, 40, 40}, outer, usable).x == -20);
}

WB_TEST(constrain_handles_reserved_right_and_bottom) {
	Rect outer{0, 0, 100, 100};
	Rect usable{0, 0, 80, 80};  /* right 20px and bottom 20px reserved */
	Rect out = constrain_to_usable(Rect{90, 90, 30, 30}, outer, usable);
	WB_CHECK(out.x == 80 - 30);
	WB_CHECK(out.y == 80 - 30);
}

WB_TEST(constrain_respects_output_origin) {
	/* second monitor at x=1920; usable inset 40px on the left (a left panel) */
	Rect outer{1920, 0, 1000, 1000};
	Rect usable{1960, 0, 960, 1000};
	WB_CHECK(constrain_to_usable(Rect{1920, 10, 50, 50}, outer, usable).x == 1960);
	/* a window already past the panel is untouched */
	WB_CHECK(constrain_to_usable(Rect{2000, 10, 50, 50}, outer, usable).x == 2000);
}

WB_TEST(clamp_resize_enforces_minimum) {
	wb::SizeHints hints{200, 100, 0, 0};  /* min 200x100, no max */
	/* dragging the bottom-right smaller than the min clamps the size, origin
	 * unchanged (right/bottom are the dragged edges). */
	Rect r = wb::clamp_resize(Rect{0, 0, 50, 50}, false, false, hints);
	WB_CHECK(r == (Rect{0, 0, 200, 100}));
}

WB_TEST(clamp_resize_enforces_maximum) {
	wb::SizeHints hints{0, 0, 300, 150};  /* max 300x150 */
	Rect r = wb::clamp_resize(Rect{0, 0, 999, 999}, false, false, hints);
	WB_CHECK(r == (Rect{0, 0, 300, 150}));
}

WB_TEST(clamp_resize_floor_is_one_pixel) {
	wb::SizeHints hints{};  /* unset */
	Rect r = wb::clamp_resize(Rect{0, 0, 0, -5}, false, false, hints);
	WB_CHECK(r.width == 1);
	WB_CHECK(r.height == 1);
}

WB_TEST(clamp_resize_anchors_fixed_edges_when_dragging_left_top) {
	wb::SizeHints hints{200, 100, 0, 0};
	/* box right edge at x=100, bottom at y=100; dragging left+top edges so the
	 * size is clamped up to the min by moving the origin, keeping right/bottom
	 * fixed at 100. */
	Rect box{60, 70, 40, 30};  /* right=100, bottom=100 */
	Rect r = wb::clamp_resize(box, true, true, hints);
	WB_CHECK(r.width == 200);
	WB_CHECK(r.height == 100);
	WB_CHECK(r.x == 100 - 200);  /* right edge preserved */
	WB_CHECK(r.y == 100 - 100);  /* bottom edge preserved */
}

WB_TEST(clamp_resize_ignores_max_below_min) {
	/* a nonsensical max < min must not shrink below the min */
	wb::SizeHints hints{200, 100, 50, 50};
	Rect r = wb::clamp_resize(Rect{0, 0, 999, 999}, false, false, hints);
	WB_CHECK(r.width == 200);
	WB_CHECK(r.height == 100);
}

WB_TEST(maximize_within_full_uses_whole_area) {
	Rect restore{10, 20, 30, 40};
	Rect area{0, 0, 800, 600};
	WB_CHECK(wb::maximize_within(restore, area, wb::MaxAxes::both()) == (Rect{0, 0, 800, 600}));
}

WB_TEST(maximize_within_none_keeps_restore) {
	Rect restore{10, 20, 30, 40};
	Rect area{0, 0, 800, 600};
	WB_CHECK(wb::maximize_within(restore, area, wb::MaxAxes::none()) == restore);
}

WB_TEST(maximize_within_horizontal_only) {
	Rect restore{10, 20, 30, 40};
	Rect area{5, 5, 790, 590};
	/* x/width from area; y/height kept from restore */
	WB_CHECK(wb::maximize_within(restore, area, {.horizontal = true}) == (Rect{5, 20, 790, 40}));
}

WB_TEST(maximize_within_vertical_only) {
	Rect restore{10, 20, 30, 40};
	Rect area{5, 5, 790, 590};
	/* y/height from area; x/width kept from restore */
	WB_CHECK(wb::maximize_within(restore, area, {.vertical = true}) == (Rect{10, 5, 30, 590}));
}

WB_TEST(ime_popup_below_the_cursor) {
	Rect out{0, 0, 1920, 1080};
	WB_CHECK(wb::place_ime_popup(Rect{100, 200, 2, 20}, 300, 120, out) ==
			(Rect{100, 220, 300, 120}));
}

WB_TEST(ime_popup_flips_above_near_the_bottom) {
	Rect out{0, 0, 1920, 1080};
	WB_CHECK(wb::place_ime_popup(Rect{100, 1000, 2, 20}, 300, 120, out) ==
			(Rect{100, 880, 300, 120}));
}

WB_TEST(ime_popup_shifts_left_at_the_right_edge) {
	Rect out{0, 0, 1920, 1080};
	WB_CHECK(wb::place_ime_popup(Rect{1800, 200, 2, 20}, 300, 120, out) ==
			(Rect{1620, 220, 300, 120}));
}

WB_TEST(ime_popup_on_a_second_output) {
	/* The output's own origin bounds it, not 0,0. */
	Rect out{1920, 0, 1280, 1024};
	WB_CHECK(wb::place_ime_popup(Rect{1900, 10, 2, 20}, 300, 120, out) ==
			(Rect{1920, 30, 300, 120}));
	WB_CHECK(wb::place_ime_popup(Rect{3150, 950, 2, 20}, 300, 120, out) ==
			(Rect{2900, 830, 300, 120}));
}

WB_TEST(ime_popup_taller_than_the_room_either_side) {
	/* No room above or below: pinned inside the output, bottom-aligned. */
	Rect out{0, 0, 800, 200};
	WB_CHECK(wb::place_ime_popup(Rect{10, 90, 2, 20}, 100, 150, out) ==
			(Rect{10, 50, 100, 150}));
}

/* Numbers at int's ends (a client's cursor rectangle, rc.xml's margins):
 * added in 64 bits, no overflow (UBSan would stop the test). */
WB_TEST(ime_popup_extreme_cursor) {
	const int M = std::numeric_limits<int>::max(), m = std::numeric_limits<int>::min();
	Rect out{0, 0, 1920, 1080};
	Rect r = wb::place_ime_popup(Rect{M, M, M, M}, 300, 120, out);
	WB_CHECK(r.x == 1620 && r.y == 960);
	r = wb::place_ime_popup(Rect{m, m, 0, 0}, 300, 120, out);
	WB_CHECK(r.x == 0 && r.y == 0);
	r = wb::place_ime_popup(Rect{1, 1, 2, 20}, M, M, out);
	WB_CHECK(r.x == 0 && r.y == 0);
}

/* Bigger than its output: its top-left on the output (it can't be made
 * smaller from here), the rest past the right and bottom edges. */
WB_TEST(ime_popup_bigger_than_the_output) {
	Rect out{1920, 0, 1280, 1024};
	WB_CHECK(wb::place_ime_popup(Rect{2500, 500, 2, 20}, 3000, 2000, out) ==
			(Rect{1920, 0, 3000, 2000}));
}

WB_TEST(apply_strut_extreme_margins) {
	const int M = std::numeric_limits<int>::max();
	Rect a = wb::apply_strut(Rect{0, 0, 1920, 1080}, wb::Strut{M, M, M, M});
	WB_CHECK(a.width == 0 && a.height == 0);
	Rect b = wb::apply_strut(Rect{100, 0, 1920, 1080}, wb::Strut{1000, 0, 1000, 0});
	WB_CHECK(b.x == 1100 && b.width == 0);
}

WB_TEST(margins_parsed_strictly) {
	WB_CHECK(wb::parse_margin("0") == 0 && wb::parse_margin(" 24 ") == 24);
	WB_CHECK(wb::parse_margin("10000") == 10000);
	for (const char *bad : {"", " ", "-5", "10001", "4294967295", "99999999999", "12px", "1.5",
			"0x10", "+3"})
		WB_CHECK(!wb::parse_margin(bad));
}
