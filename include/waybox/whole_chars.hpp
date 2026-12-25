#ifndef WB_WHOLE_CHARS_HPP
#define WB_WHOLE_CHARS_HPP

/*
 * UTF-8 text cut to a size: at a character's start, never inside one (D-Bus
 * takes no string that isn't whole, and a card would show the rest as
 * escaped bytes).
 */
#include <cstddef>
#include <string_view>

namespace wb {

/* The start of `s`, at most `max` bytes. */
inline std::string_view whole_chars(std::string_view s, size_t max) {
	if (s.size() <= max)
		return s;
	size_t at = max;
	while (at > 0 && (static_cast<unsigned char>(s[at]) & 0xc0) == 0x80)
		--at;
	return s.substr(0, at);
}

}  // namespace wb

#endif /* WB_WHOLE_CHARS_HPP */
