/*
 * Private windows, the parts without the compositor (private_windows.hpp):
 * what the rules say, what a desktop file says. Unit-tested.
 */
#include "waybox/private_windows.hpp"

#include <ranges>

#include <algorithm>

namespace wb {

std::optional<bool> rules_say_private(const std::vector<AppRule> &rules, std::string_view app_id,
		std::string_view title, std::string_view tag) {
	/* The first matching rule that says it: a broad rule before it (one
	 * maximizing everything) doesn't swallow it. */
	auto it = std::ranges::find_if(rules, [&](const AppRule &r) {
		return r.keep_private && app_rule_matches(r, app_id, title, tag);
	});
	return it != rules.end() ? it->keep_private : std::nullopt;
}

bool desktop_file_says_private(std::string_view text) {
	/* The key in [Desktop Entry] (the Desktop Entry spec: "key=value"
	 * lines, spaces around "=" allowed, booleans "true" or "false"; a
	 * later group ends the entry's). Plain C++: no GLib needed. */
	bool in_entry = false;
	for (auto part : text | std::views::split('\n')) {
		std::string_view line(part.begin(), part.end());
		if (!line.empty() && line.back() == '\r')
			line.remove_suffix(1);
		if (line.starts_with('[')) {
			in_entry = line == "[Desktop Entry]";
			continue;
		}
		if (!in_entry || !line.starts_with("X-AgentTools-Sensitive"))
			continue;
		std::string_view rest = line.substr(std::string_view("X-AgentTools-Sensitive").size());
		auto trim = [](std::string_view s) {
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
				s.remove_prefix(1);
			while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
				s.remove_suffix(1);
			return s;
		};
		rest = trim(rest);
		if (rest.starts_with('='))
			return trim(rest.substr(1)) == "true";
	}
	return false;
}

}  // namespace wb
