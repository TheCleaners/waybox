#include "wb_test.hpp"

#include "waybox/desktops.hpp"

#include <type_traits>
#include <utility>

using wb::desktop_name;
using wb::desktop_target;
using wb::parse_desktop_count;
using D = wb::DesktopIndex;

/* 0-based inside, 1-based for people; nothing crosses on its own. */
static_assert(!std::is_convertible_v<int, wb::DesktopIndex>);
static_assert(!std::is_convertible_v<wb::DesktopIndex, int>);
template <class T>
concept braced_from_ints = requires { T{1, 2}; };

WB_TEST(desktop_index_crossing) {
	static_assert(D::from_number(1) == D{0});
	static_assert(D{3}.number() == 4);
	static_assert(D::from_number(7).number() == 7);
	static_assert(D{} == D{0});
	WB_CHECK(D{1} < D{2} && D{2} > D{1} && D{2} != D{1});
	WB_CHECK(D{0}.below(1) && D{3}.below(4) && !D{4}.below(4) && !D{-1}.below(4));
	/* Braces don't sneak a number in either (no aggregate brace elision). */
	struct Two {
		D a, b;
	};
	static_assert(!braced_from_ints<Two>);
	static_assert(braced_from_ints<std::pair<int, int>>);  /* (the probe works) */
}

WB_TEST(target_by_number_is_one_based) {
	WB_CHECK(desktop_target("1", D{2}, D{0}, 4, true) == D{0});
	WB_CHECK(desktop_target("4", D{0}, D{0}, 4, true) == D{3});
	WB_CHECK(!desktop_target("0", D{0}, D{0}, 4, true));
	WB_CHECK(!desktop_target("5", D{0}, D{0}, 4, true));
	WB_CHECK(!desktop_target("2x", D{0}, D{0}, 4, true));
	WB_CHECK(!desktop_target("bogus", D{0}, D{0}, 4, true));
}

WB_TEST(target_directions_wrap_only_when_asked) {
	WB_CHECK(desktop_target("next", D{0}, D{0}, 4, true) == D{1});
	WB_CHECK(desktop_target("right", D{3}, D{0}, 4, true) == D{0});
	WB_CHECK(desktop_target("right", D{3}, D{0}, 4, false) == D{3});
	WB_CHECK(desktop_target("left", D{0}, D{0}, 4, true) == D{3});
	WB_CHECK(desktop_target("previous", D{0}, D{0}, 4, false) == D{0});
	WB_CHECK(desktop_target("left", D{2}, D{0}, 4, false) == D{1});
	/* One row of desktops: vertical moves stay put. */
	WB_CHECK(desktop_target("up", D{2}, D{0}, 4, true) == D{2});
	WB_CHECK(desktop_target("down", D{2}, D{0}, 4, true) == D{2});
	/* A single desktop never moves. */
	WB_CHECK(desktop_target("right", D{0}, D{0}, 1, true) == D{0});
}

WB_TEST(target_current_and_last) {
	WB_CHECK(desktop_target("current", D{2}, D{1}, 4, true) == D{2});
	WB_CHECK(desktop_target("", D{2}, D{1}, 4, true) == D{2});
	WB_CHECK(desktop_target("last", D{2}, D{1}, 4, true) == D{1});
	/* A "last" desktop removed by a reconfigure falls back to the current. */
	WB_CHECK(desktop_target("last", D{1}, D{6}, 4, true) == D{1});
	WB_CHECK(!desktop_target("1", D{0}, D{0}, 0, true));
}

WB_TEST(names_fall_back_to_numbers) {
	wb::DesktopConfig config;
	config.names = {"web", "", "mail"};
	WB_CHECK_EQ(desktop_name(config, D{0}), std::string("web"));
	WB_CHECK_EQ(desktop_name(config, D{1}), std::string("Desktop 2"));
	WB_CHECK_EQ(desktop_name(config, D{2}), std::string("mail"));
	WB_CHECK_EQ(desktop_name(config, D{3}), std::string("Desktop 4"));
}

WB_TEST(count_is_clamped) {
	WB_CHECK_EQ(parse_desktop_count("6", 4), 6);
	WB_CHECK_EQ(parse_desktop_count(" 2\n", 4), 2);
	WB_CHECK_EQ(parse_desktop_count("0", 4), 1);
	WB_CHECK_EQ(parse_desktop_count("1000", 4), wb::kMaxDesktops);
	WB_CHECK_EQ(parse_desktop_count("many", 4), 4);
	WB_CHECK_EQ(parse_desktop_count("", 4), 4);
}

WB_TEST(popup_time_parsing) {
	WB_CHECK(wb::parse_popup_time("875", 1) == 875);
	WB_CHECK(wb::parse_popup_time(" 0 ", 1) == 0);
	WB_CHECK(wb::parse_popup_time("99999", 1) == 10000);
	WB_CHECK(wb::parse_popup_time("-5", 1) == 0);
	WB_CHECK(wb::parse_popup_time("", 875) == 875);
	WB_CHECK(wb::parse_popup_time("soon", 875) == 875);
	WB_CHECK(wb::DesktopConfig{}.popup_time_ms == 875);  /* Openbox's default */
}
