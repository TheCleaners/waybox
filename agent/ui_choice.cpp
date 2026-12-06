/* The user's choice of what shows Agent UI (ui_choice.hpp). */
#include "ui_choice.hpp"

#include <algorithm>

#include "waybox/ini_doc.hpp"

namespace wb::agent {

namespace {

std::string trim(std::string_view s) {
	size_t b = s.find_first_not_of(" \t"), e = s.find_last_not_of(" \t");
	return b == std::string_view::npos ? std::string() : std::string(s.substr(b, e - b + 1));
}

}  // namespace

const std::vector<std::string> &ui_choice_kinds() {
	static const std::vector<std::string> kinds{"ask", "choose", "form", "output", "progress", "notify", "pick_file"};
	return kinds;
}

bool ui_choice_by_provider(const std::string &kind) {
	return kind != "notify" && kind != "pick_file" && std::ranges::find(ui_choice_kinds(), kind) != ui_choice_kinds().end();
}

void UiChoice::apply(std::string_view ini_text, std::vector<std::string> &notes) {
	auto doc = ini::Document::parse(ini_text);
	for (const auto &[key, value] : doc.entries("Agent UI")) {
		if (std::ranges::find(ui_choice_kinds(), key) == ui_choice_kinds().end()) {
			notes.push_back("[Agent UI] " + key + ": not a kind (ask, choose, form, output, progress, notify, pick_file)");
			continue;
		}
		Kind k;
		std::string v = trim(value);
		if (v == "off") {
			k.off = true;
		} else if (!v.empty()) {
			if (!ui_choice_by_provider(key)) {
				notes.push_back("[Agent UI] " + key + "=" + v + ": only \"off\" (it's never a provider's)");
				continue;
			}
			size_t at = 0;
			while (at <= v.size()) {
				size_t end = v.find(';', at);
				if (end == std::string::npos)
					end = v.size();
				std::string id = trim(std::string_view(v).substr(at, end - at));
				if (!id.empty() && std::ranges::find(k.first, id) == k.first.end())
					k.first.push_back(id);
				at = end + 1;
			}
		}
		/* (empty: as without a choice, over a distribution's) */
		kinds[key] = std::move(k);
	}
}

bool UiChoice::off(const std::string &kind) const {
	auto it = kinds.find(kind);
	return it != kinds.end() && it->second.off;
}

std::vector<std::string> UiChoice::order(const std::string &kind, const std::vector<std::string> &ids) const {
	std::vector<std::string> out;
	if (auto it = kinds.find(kind); it != kinds.end())
		for (const std::string &id : it->second.first)
			if (std::ranges::find(ids, id) != ids.end())
				out.push_back(id);
	for (const std::string &id : ids)
		if (std::ranges::find(out, id) == out.end())
			out.push_back(id);
	return out;
}

}  // namespace wb::agent
