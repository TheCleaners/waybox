#include "waybox/script_ui.hpp"

#include <algorithm>
#include <cmath>

#include <xkbcommon/xkbcommon.h>

namespace wb {

LevelBar level_bar(int width, double level, double max) {
	LevelBar b;
	if (width <= 0 || !(max >= 1.0))
		return b;
	const double v = std::clamp(level, 0.0, max);
	b.fill = static_cast<int>(std::lround(width * std::min(v, 1.0) / max));
	if (max > 1.0) {
		b.mark = static_cast<int>(std::lround(width / max));
		if (v > 1.0)
			b.boost = static_cast<int>(std::lround(width * (v - 1.0) / max));
	}
	return b;
}

Color boost_color(const Color &on) {
	constexpr Color amber{0xE0, 0x9A, 0x2B, 0xFF};
	int dr = on.r - amber.r, dg = on.g - amber.g, db = on.b - amber.b;
	if (dr * dr + dg * dg + db * db < 110 * 110)
		return Color{0xD9, 0x3F, 0x3F, 0xFF};
	return amber;
}

bool field_key(std::string &text, uint32_t sym, bool plain, size_t max) {
	if (sym == XKB_KEY_BackSpace) {
		/* (a whole character: its continuation bytes too) */
		while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80)
			text.pop_back();
		if (!text.empty())
			text.pop_back();
		return true;
	}
	if (!plain)
		return false;
	char buf[8] = {};
	int len = xkb_keysym_to_utf8(sym, buf, sizeof buf);
	/* (len counts the NUL; a control character isn't typed) */
	if (len <= 1 || static_cast<unsigned char>(buf[0]) < 0x20 || buf[0] == 0x7F)
		return false;
	if (text.size() + static_cast<size_t>(len - 1) <= max)
		text.append(buf, static_cast<size_t>(len - 1));
	return true;
}

}  // namespace wb
