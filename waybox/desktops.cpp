/*
 * Pure virtual-desktop logic. Standard-library only, so it links into the
 * standalone unit test.
 */
#include "waybox/desktops.hpp"

#include <algorithm>

#include <charconv>

namespace wb {

std::optional<DesktopIndex> desktop_target(std::string_view to, DesktopIndex current,
		DesktopIndex last, int count, bool wrap) {
	if (count <= 0)
		return std::nullopt;
	if (to.empty() || to == "current")
		return current;
	if (to == "last")
		return last.below(count) ? last : current;
	if (to == "up" || to == "down")
		return current;

	int step = 0;
	if (to == "next" || to == "right")
		step = 1;
	else if (to == "previous" || to == "left")
		step = -1;
	if (step != 0) {
		DesktopIndex target{current.index + step};
		if (!target.below(count))
			target = wrap ? DesktopIndex{(target.index + count) % count} : current;
		return target;
	}

	int n = 0;
	auto [end, ec] = std::from_chars(to.data(), to.data() + to.size(), n);
	if (ec != std::errc{} || end != to.data() + to.size() || n < 1 || n > count)
		return std::nullopt;
	return DesktopIndex::from_number(n);
}

std::string desktop_name(const DesktopConfig &config, DesktopIndex desktop) {
	if (desktop.below(static_cast<int>(config.names.size())) &&
			!config.names[desktop.index].empty())
		return config.names[desktop.index];
	return "Desktop " + std::to_string(desktop.number());
}

int parse_popup_time(std::string_view text, int fallback) {
	while (!text.empty() && (text.front() == ' ' || text.front() == '\n' ||
			text.front() == '\t'))
		text.remove_prefix(1);
	while (!text.empty() && (text.back() == ' ' || text.back() == '\n' ||
			text.back() == '\t'))
		text.remove_suffix(1);
	int ms = 0;
	auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), ms);
	if (text.empty() || ec != std::errc{} || end != text.data() + text.size())
		return fallback;
	return std::clamp(ms, 0, 10000);
}

int parse_desktop_count(std::string_view text, int fallback) {
	while (!text.empty() && (text.front() == ' ' || text.front() == '\n' ||
			text.front() == '\t'))
		text.remove_prefix(1);
	while (!text.empty() && (text.back() == ' ' || text.back() == '\n' ||
			text.back() == '\t'))
		text.remove_suffix(1);
	int n = 0;
	auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
	if (ec != std::errc{} || end != text.data() + text.size())
		return fallback;
	if (n < 1)
		return 1;
	return n > kMaxDesktops ? kMaxDesktops : n;
}

}  // namespace wb
