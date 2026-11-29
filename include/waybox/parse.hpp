#pragma once

/* One way to read a setting's text as a type, whichever type:
 *
 *   wb::parse<int>("12")         whole numbers, strictly (numbers.hpp)
 *   wb::parse<double>("1.5")     a point, whatever the locale
 *   wb::parse<bool>("On")        yes/true/on/1, no/false/off/0, any case
 *   wb::parse<Justify>("centre") an enum by its names (enum_names.hpp)
 *
 * Each is nothing when the text isn't one. The bool words are Openbox's
 * (it reads yes, true and on, in any case), with Waybox's 1 and 0. */

#include <concepts>
#include <optional>
#include <string_view>

#include "waybox/enum_names.hpp"
#include "waybox/numbers.hpp"

namespace wb {

template <class T>
	requires (std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>
std::optional<T> parse(std::string_view text) {
	return parse_number<T>(text);
}

template <NamedEnum T>
constexpr std::optional<T> parse(std::string_view text) {
	return enum_from_name<T>(text);
}

namespace parse_detail {

/* (a table, so the words are read as an enum's names are) */
enum class Truth { True, False };

}  // namespace parse_detail

template <>
struct EnumNames<parse_detail::Truth> {
	static constexpr std::pair<parse_detail::Truth, std::string_view> table[] = {
		{parse_detail::Truth::True, "yes"}, {parse_detail::Truth::True, "true"},
		{parse_detail::Truth::True, "on"}, {parse_detail::Truth::True, "1"},
		{parse_detail::Truth::False, "no"}, {parse_detail::Truth::False, "false"},
		{parse_detail::Truth::False, "off"}, {parse_detail::Truth::False, "0"},
	};
	static constexpr bool ignore_case = true;
};

template <std::same_as<bool> T>
constexpr std::optional<T> parse(std::string_view text) {
	constexpr std::string_view space = " \t\r\n";
	size_t first = text.find_first_not_of(space);
	if (first == std::string_view::npos)
		return std::nullopt;
	text = text.substr(first, text.find_last_not_of(space) - first + 1);
	auto truth = enum_from_name<parse_detail::Truth>(text);
	if (!truth)
		return std::nullopt;
	return *truth == parse_detail::Truth::True;
}

}  // namespace wb
