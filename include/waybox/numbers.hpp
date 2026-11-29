#ifndef WB_NUMBERS_HPP
#define WB_NUMBERS_HPP

/*
 * Numbers read from and written to text, whatever the locale: Waybox and
 * wbconf run in the user's (setlocale(LC_ALL, "")), where strtod, atof,
 * sscanf and printf("%g") read and write "1,5" for 1.5 under a German or
 * French LC_NUMERIC. Config files, themes and the formats wbconf writes
 * (JSONC, TOML) always use '.'.
 *
 * parse_number: the whole text a number (ASCII whitespace around it
 * trimmed, a leading '+' allowed), within its type's range, finite;
 * otherwise nothing. format_number: the shortest text that reads back as
 * the same double ("1.5", "30", "1e+20").
 *
 * std::from_chars and std::to_chars do it, except where a library lacks
 * floating-point from_chars (libc++ 19: its overloads are deleted, and no
 * flag brings them): there numbers.cpp falls back to strtod_l in the "C"
 * locale, chosen by the standard's feature-test macro, in that one place.
 */
#include <charconv>
#include <concepts>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace wb {

namespace detail {

/* Trimmed of ASCII whitespace, a leading '+' dropped; "" if that can't be
 * a number's ("+-1"). (Inline: integers need nothing else.) */
inline std::string_view number_text(std::string_view s) {
	constexpr std::string_view space = " \t\r\n\f\v";
	size_t first = s.find_first_not_of(space);
	if (first == std::string_view::npos)
		return {};
	s = s.substr(first, s.find_last_not_of(space) - first + 1);
	if (s.starts_with('+')) {
		s.remove_prefix(1);
		if (s.starts_with('-') || s.starts_with('+'))
			return {};
	}
	return s;
}

std::optional<double> parse_double(std::string_view s);  /* (numbers.cpp) */

}  // namespace detail

template <class T>
	requires (std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>
std::optional<T> parse_number(std::string_view s) {
	s = detail::number_text(s);
	if (s.empty())
		return std::nullopt;
	if constexpr (std::floating_point<T>) {
		std::optional<double> d = detail::parse_double(s);
		if (!d || (std::same_as<T, float> && (*d > std::numeric_limits<float>::max() ||
				*d < std::numeric_limits<float>::lowest())))
			return std::nullopt;
		return static_cast<T>(*d);
	} else {
		T v{};
		auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
		if (ec != std::errc{} || end != s.data() + s.size())
			return std::nullopt;
		return v;
	}
}

std::string format_number(double d);

/* A whole number read the way atoi reads one, and Openbox reads rc.xml
 * (and libXcursor XCURSOR_SIZE): leading whitespace, a sign, then digits,
 * whatever follows ignored ("12px" is 12, "1.5" is 1). Unlike atoi, text
 * with no digits ("abc", "") is nothing rather than 0, and so is a number
 * past T's range. */
template <class T>
	requires std::integral<T> && (!std::same_as<T, bool>)
std::optional<T> leading_number(std::string_view s) {
	constexpr std::string_view space = " \t\r\n\f\v";
	size_t at = s.find_first_not_of(space);
	if (at == std::string_view::npos)
		return std::nullopt;
	s.remove_prefix(at);
	if (s.starts_with('+') && !s.substr(1).starts_with('-'))
		s.remove_prefix(1);
	T v{};
	auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
	if (ec != std::errc{})
		return std::nullopt;
	return v;
}

}  // namespace wb

#endif /* WB_NUMBERS_HPP */
