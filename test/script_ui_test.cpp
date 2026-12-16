#include "wb_test.hpp"

#include <string>

#include <xkbcommon/xkbcommon.h>

#include "waybox/script_ui.hpp"

using wb::level_bar;

WB_TEST(level_bar_plain) {
	auto b = level_bar(200, 0.62, 1.0);
	WB_CHECK(b.fill == 124 && b.mark == 0 && b.boost == 0);
	WB_CHECK(level_bar(200, 0, 1.0).fill == 0);
	WB_CHECK(level_bar(200, 1, 1.0).fill == 200);
	/* Out of range: clamped. */
	WB_CHECK(level_bar(200, 1.7, 1.0).fill == 200 && level_bar(200, 1.7, 1.0).boost == 0);
	WB_CHECK(level_bar(200, -3, 1.0).fill == 0);
	/* Nothing to draw. */
	WB_CHECK(level_bar(0, 0.5, 1.0).fill == 0);
	WB_CHECK(level_bar(-5, 0.5, 1.0).fill == 0);
	WB_CHECK(level_bar(200, 0.5, 0.5).fill == 0);  /* (a max under 1: not a bar) */
}

WB_TEST(level_bar_boost) {
	/* Max 1.5: 100% two thirds along, the boost after it. */
	auto b = level_bar(300, 1.2, 1.5);
	WB_CHECK(b.fill == 200 && b.mark == 200 && b.boost == 40);
	b = level_bar(300, 0.6, 1.5);
	WB_CHECK(b.fill == 120 && b.mark == 200 && b.boost == 0);
	b = level_bar(300, 9, 1.5);
	WB_CHECK(b.fill == 200 && b.boost == 100);  /* (all the way: fill and boost) */
	b = level_bar(300, 1.0, 1.5);
	WB_CHECK(b.fill == 200 && b.boost == 0);
	b = level_bar(300, 0.95, 1.5);
	WB_CHECK(b.fill == 190 && b.boost == 0);
}

WB_TEST(boost_color_stands_out) {
	wb::Color blue{0x4A, 0x90, 0xD9, 0xFF};
	wb::Color orange{0xF0, 0x80, 0x20, 0xFF};
	wb::Color amber = wb::boost_color(blue);
	WB_CHECK(amber.r == 0xE0 && amber.g == 0x9A && amber.b == 0x2B);
	wb::Color red = wb::boost_color(orange);
	WB_CHECK(red.r == 0xD9 && red.g == 0x3F && red.b == 0x3F);
	/* Amber itself: red. */
	WB_CHECK(wb::boost_color(amber).g == 0x3F);
}

WB_TEST(field_typing) {
	std::string t;
	WB_CHECK(wb::field_key(t, XKB_KEY_a, true, 10) && t == "a");
	WB_CHECK(wb::field_key(t, XKB_KEY_B, true, 10) && t == "aB");
	WB_CHECK(wb::field_key(t, XKB_KEY_space, true, 10) && t == "aB ");
	WB_CHECK(wb::field_key(t, XKB_KEY_eacute, true, 10) && t == "aB \xc3\xa9");
	/* BackSpace: the whole character (both bytes), then one more. */
	WB_CHECK(wb::field_key(t, XKB_KEY_BackSpace, true, 10) && t == "aB ");
	WB_CHECK(wb::field_key(t, XKB_KEY_BackSpace, false, 10) && t == "aB");
	/* With Ctrl, Alt or Super: not typing (a shortcut's). */
	WB_CHECK(!wb::field_key(t, XKB_KEY_c, false, 10) && t == "aB");
	/* Not characters: not the field's. */
	WB_CHECK(!wb::field_key(t, XKB_KEY_Return, true, 10));
	WB_CHECK(!wb::field_key(t, XKB_KEY_Up, true, 10));
	WB_CHECK(!wb::field_key(t, XKB_KEY_Escape, true, 10));
	WB_CHECK(!wb::field_key(t, XKB_KEY_Delete, true, 10));
	WB_CHECK(t == "aB");
	/* Empty: BackSpace still the field's, nothing removed. */
	std::string e;
	WB_CHECK(wb::field_key(e, XKB_KEY_BackSpace, true, 10) && e.empty());
}

WB_TEST(field_full) {
	std::string t = "abc";
	/* At the most: taken, not added. */
	WB_CHECK(wb::field_key(t, XKB_KEY_d, true, 3) && t == "abc");
	t = "ab";
	WB_CHECK(wb::field_key(t, XKB_KEY_d, true, 3) && t == "abd");
	/* A two-byte character that wouldn't fit whole: not added. */
	t = "ab";
	WB_CHECK(wb::field_key(t, XKB_KEY_eacute, true, 3) && t == "ab");
	t = "a";
	WB_CHECK(wb::field_key(t, XKB_KEY_eacute, true, 3) && t == "a\xc3\xa9");
}
