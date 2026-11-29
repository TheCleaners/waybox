#ifndef WB_CONTAINS_HPP
#define WB_CONTAINS_HPP

/*
 * Whether a string holds a character or a piece of text: C++23's
 * string::contains and string_view::contains, until the project's standard
 * (C++20) has them. Then each call becomes `text.contains(part)`.
 */
#include <string_view>

namespace wb {

constexpr bool contains(std::string_view text, std::string_view part) noexcept {
	return text.find(part) != std::string_view::npos;
}

constexpr bool contains(std::string_view text, char c) noexcept {
	return text.find(c) != std::string_view::npos;
}

}  // namespace wb

#endif
