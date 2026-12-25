#include "wb_test.hpp"

#include "waybox/whole_chars.hpp"

using wb::whole_chars;

WB_TEST(whole_chars_cuts_between_characters) {
	WB_CHECK(whole_chars("abc", 3) == "abc" && whole_chars("abc", 2) == "ab" && whole_chars("", 0).empty());
	/* 2, 3 and 4 bytes: whole or not there. */
	WB_CHECK(whole_chars("a\u00e9", 3) == "a\u00e9" && whole_chars("a\u00e9", 2) == "a");
	WB_CHECK(whole_chars("\u65e5\u672c", 5) == "\u65e5" && whole_chars("\u65e5\u672c", 3) == "\u65e5" &&
			whole_chars("\u65e5\u672c", 2).empty());
	WB_CHECK(whole_chars("\U0001f600x", 4) == "\U0001f600" && whole_chars("\U0001f600x", 3).empty());
}
