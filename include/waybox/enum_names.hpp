#pragma once

/* Names for enums, from one table each: what rc.xml (or a page, or IPC)
 * spells them, read and written by the same rows.
 *
 *   template <> struct EnumNames<Justify> {
 *       static constexpr std::pair<Justify, std::string_view> table[] = {
 *           {Justify::Left, "left"}, {Justify::Center, "center"},
 *           {Justify::Center, "centre"},  // read too, never written
 *           {Justify::Right, "right"}};
 *   };
 *   enum_from_name<Justify>("centre")  -> Justify::Center
 *   enum_name(Justify::Center)         -> "center"
 *
 * A value's first row is the name written; later rows for it are aliases,
 * read only. `static constexpr bool ignore_case = true;` in a table makes
 * reading it ignore ASCII case (Openbox's font places). */

#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace wb {

template <class E>
struct EnumNames;  /* (specialized next to each enum) */

template <class E>
concept NamedEnum = std::is_enum_v<E> && requires {
	{ EnumNames<E>::table[0].first } -> std::convertible_to<E>;
	{ EnumNames<E>::table[0].second } -> std::convertible_to<std::string_view>;
};

namespace enum_names_detail {

constexpr char lower(char c) {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

template <class E>
constexpr bool same_name(std::string_view a, std::string_view b) {
	if constexpr (requires { EnumNames<E>::ignore_case; }) {
		if constexpr (EnumNames<E>::ignore_case) {
			if (a.size() != b.size())
				return false;
			for (size_t i = 0; i < a.size(); ++i)
				if (lower(a[i]) != lower(b[i]))
					return false;
			return true;
		}
	}
	return a == b;
}

}  // namespace enum_names_detail

/* The value `name` names, any of its rows; nothing if none does. */
template <NamedEnum E>
constexpr std::optional<E> enum_from_name(std::string_view name) {
	for (const auto &[value, row] : EnumNames<E>::table)
		if (enum_names_detail::same_name<E>(row, name))
			return value;
	return std::nullopt;
}

/* The name written for `value` (its first row); "" if it has none. */
template <NamedEnum E>
constexpr std::string_view enum_name(E value) {
	for (const auto &[v, row] : EnumNames<E>::table)
		if (v == value)
			return row;
	return {};
}

}  // namespace wb
