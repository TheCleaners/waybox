#include "wb_test.hpp"

#include "waybox/parse.hpp"
#include "waybox/style.hpp"

#include <clocale>
#include <cstdlib>

#include "waybox/numbers.hpp"

using wb::format_number;
using wb::parse_number;

/* (Run twice by the build: in the C locale, and in a comma-decimal one.) */

WB_TEST(numbers_read_a_point_whatever_the_locale) {
	WB_CHECK(parse_number<double>("1.5") == 1.5);
	WB_CHECK(parse_number<double>(" 0.25\n") == 0.25);
	WB_CHECK(parse_number<double>("+2") == 2.0);
	WB_CHECK(parse_number<double>("-1e3") == -1000.0);
	WB_CHECK(parse_number<float>("0.5") == 0.5f);
	/* the whole text, a number, finite */
	for (const char *bad : {"", " ", "1,5", "1.5x", "x1.5", "+-1", "++1", "inf", "nan", "0x10", "1 2"})
		WB_CHECK(!parse_number<double>(bad));
	WB_CHECK(!parse_number<float>("1e40"));  /* (past a float's range) */
}

WB_TEST(numbers_integers) {
	WB_CHECK(parse_number<int>("42") == 42);
	WB_CHECK(parse_number<int>(" -7 ") == -7);
	WB_CHECK(parse_number<long>("+12") == 12L);
	for (const char *bad : {"4.2", "12abc", "", "99999999999", "0x1f"})
		WB_CHECK(!parse_number<int>(bad));
	WB_CHECK(!parse_number<unsigned>("-1"));
}

WB_TEST(numbers_leading_digits_as_openbox_reads_them) {
	using wb::leading_number;
	WB_CHECK(leading_number<int>("12px") == 12);
	WB_CHECK(leading_number<int>("1.5") == 1);
	WB_CHECK(leading_number<int>("  -3 apples") == -3);
	WB_CHECK(leading_number<int>("+8") == 8);
	WB_CHECK(leading_number<unsigned>("24abc") == 24u);
	/* no digits, or too big: nothing (atoi's 0 would be taken as a value) */
	for (const char *none : {"abc", "", "  ", "px12", "+-1", "-", "99999999999"})
		WB_CHECK(!leading_number<int>(none));
	WB_CHECK(!leading_number<unsigned>("-1"));
}

WB_TEST(numbers_written_with_a_point_and_shortest) {
	WB_CHECK(format_number(1.5) == "1.5");
	WB_CHECK(format_number(30) == "30");
	WB_CHECK(format_number(0.1) == "0.1");
	WB_CHECK(format_number(-2.25) == "-2.25");
	WB_CHECK(parse_number<double>(format_number(1.0 / 3)) == 1.0 / 3);  /* (round trip) */
}

/* The locale the build chose is in force (when it chose one): the point of
 * running these twice. */
WB_TEST(numbers_the_locale_in_force) {
	if (std::getenv("WB_TEST_LOCALE") == nullptr)
		return;
	char buf[16];
	std::snprintf(buf, sizeof buf, "%.1f", 1.5);
	WB_CHECK(std::string(buf) == "1,5");  /* (printf does follow it: the bug's cause) */
}

WB_TEST(parse_reads_each_type_one_way) {
	using wb::parse;
	/* Openbox's words for a yes and a no, in any case, and Waybox's 1/0. */
	for (const char *yes : {"yes", "True", "ON", " on ", "1"})
		WB_CHECK(parse<bool>(yes) == true);
	for (const char *no : {"no", "FALSE", "Off", "0"})
		WB_CHECK(parse<bool>(no) == false);
	for (const char *neither : {"", "maybe", "2", "y", "enabled"})
		WB_CHECK(!parse<bool>(neither));
	WB_CHECK(parse<int>(" 12 ") == 12 && !parse<int>("12px"));
	WB_CHECK(parse<double>("1.5") == 1.5);
	WB_CHECK(parse<wb::SwitcherOrder>("stacking") == wb::SwitcherOrder::Stacking &&
			!parse<wb::SwitcherOrder>("stack"));
}
