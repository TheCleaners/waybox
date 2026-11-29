/*
 * Numbers read from and written to text, whatever the locale (numbers.hpp).
 */
#include "waybox/numbers.hpp"

#include <array>
#include <cmath>
#include <version>

#ifndef __cpp_lib_to_chars
#include <clocale>
#include <cstdlib>
#if __has_include(<xlocale.h>)
#include <xlocale.h>  /* (FreeBSD: strtod_l) */
#endif
#endif

namespace wb {

namespace detail {

std::string_view number_text(std::string_view s) {
	constexpr std::string_view space = " \t\r\n\f\v";
	size_t first = s.find_first_not_of(space);
	if (first == std::string_view::npos)
		return {};
	s = s.substr(first, s.find_last_not_of(space) - first + 1);
	if (s.starts_with('+')) {
		s.remove_prefix(1);
		if (s.starts_with('-') || s.starts_with('+'))
			return {};  /* ("+-1": not a number) */
	}
	return s;
}

std::optional<double> parse_double(std::string_view s) {
	double d = 0;
#ifdef __cpp_lib_to_chars
	auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), d);
	if (ec != std::errc{} || end != s.data() + s.size())
		return std::nullopt;
#else
	/* (no floating-point from_chars here: strtod in the "C" locale, never
	 * the user's) */
	static const locale_t c = newlocale(LC_ALL_MASK, "C", nullptr);
	std::string text(s);  /* (strtod_l needs a terminated string) */
	char *end = nullptr;
	d = strtod_l(text.c_str(), &end, c);
	if (end != text.c_str() + text.size() || text.starts_with(' ') || text.starts_with('\t') ||
			text.starts_with("0x") || text.starts_with("0X") || text.starts_with("-0x"))
		return std::nullopt;  /* (as from_chars: no hex, no leading space) */
#endif
	if (!std::isfinite(d))
		return std::nullopt;
	return d;
}

}  // namespace detail

std::string format_number(double d) {
	std::array<char, 32> buf{};
	auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), d);
	return ec == std::errc{} ? std::string(buf.data(), end) : std::string("0");
}

}  // namespace wb
