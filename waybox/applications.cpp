/*
 * Pure per-application rule matching: the standard library and libc's
 * POSIX regex (for match="regex"), so it links into the standalone unit
 * test.
 */
#include "waybox/numbers.hpp"
#include "waybox/applications.hpp"

#include <regex.h>

#include <algorithm>
#include <string>

namespace wb {

namespace {

/* A pattern of `kind` against `text`; a regex that doesn't compile, never.
 * (Compiled each time: rules are few and windows open rarely.) */
bool pattern_match(AppRule::Patterns kind, const std::string &pattern, std::string_view text) {
	if (kind == AppRule::Patterns::Glob)
		return glob_match(pattern, text);
	regex_t re;
	int flags = REG_EXTENDED | REG_NOSUB | (kind == AppRule::Patterns::IRegex ? REG_ICASE : 0);
	if (regcomp(&re, pattern.c_str(), flags) != 0)
		return false;
	bool hit = regexec(&re, std::string(text).c_str(), 0, nullptr, 0) == 0;
	regfree(&re);
	return hit;
}

}  // namespace

std::string app_rule_pattern_error(const AppRule &rule) {
	if (rule.patterns == AppRule::Patterns::Glob)
		return "";
	int flags = REG_EXTENDED | REG_NOSUB |
			(rule.patterns == AppRule::Patterns::IRegex ? REG_ICASE : 0);
	for (const auto &[what, p] : {std::pair<const char *, const std::string *>{"class",
			&rule.class_pattern}, {"name", &rule.name_pattern}, {"title", &rule.title_pattern},
			{"tag", &rule.tag_pattern}}) {
		if (p->empty())
			continue;
		regex_t re;
		int err = regcomp(&re, p->c_str(), flags);
		if (err == 0) {
			regfree(&re);
			continue;
		}
		char msg[256];
		regerror(err, &re, msg, sizeof msg);
		return std::string(what) + ": " + msg;
	}
	return "";
}

bool glob_match(std::string_view pattern, std::string_view text) {
	std::size_t p = 0;
	std::size_t t = 0;
	std::size_t star = std::string_view::npos;
	std::size_t star_t = 0;

	while (t < text.size()) {
		if (p < pattern.size() &&
				(pattern[p] == '?' || pattern[p] == text[t])) {
			++p;
			++t;
		} else if (p < pattern.size() && pattern[p] == '*') {
			star = p++;       /* remember the '*' and retry it on backtrack */
			star_t = t;
		} else if (star != std::string_view::npos) {
			p = star + 1;     /* let the last '*' absorb one more char */
			t = ++star_t;
		} else {
			return false;
		}
	}
	while (p < pattern.size() && pattern[p] == '*')
		++p;
	return p == pattern.size();
}

bool app_rule_matches(const AppRule &rule, std::string_view app_id, std::string_view title,
		std::string_view tag) {
	auto k = rule.patterns;
	if (!rule.class_pattern.empty() && !pattern_match(k, rule.class_pattern, app_id))
		return false;
	if (!rule.name_pattern.empty() && !pattern_match(k, rule.name_pattern, app_id))
		return false;
	if (!rule.title_pattern.empty() && !pattern_match(k, rule.title_pattern, title))
		return false;
	/* A tag pattern never matches a window without a tag. */
	if (!rule.tag_pattern.empty() && (tag.empty() || !pattern_match(k, rule.tag_pattern, tag)))
		return false;
	/* A rule with no patterns at all matches everything; that is the
	 * caller's choice (Openbox treats it the same way). */
	return true;
}

const AppRule *match_app_rule(const std::vector<AppRule> &rules,
		std::string_view app_id, std::string_view title, std::string_view tag) {
	auto it = std::ranges::find_if(rules, [&](const AppRule &r) {
		return app_rule_matches(r, app_id, title, tag);
	});
	return it != rules.end() ? &*it : nullptr;
}

std::optional<int> resolve_position(std::string_view spec, int start, int size, int window) {
	if (spec == "center")
		return start + (size - window) / 2;
	bool far = !spec.empty() && spec[0] == '-';
	std::string_view n = far ? spec.substr(1) : spec;
	bool percent = !n.empty() && n.back() == '%';
	if (percent)
		n.remove_suffix(1);
	if (n.empty() || n.size() > 6 || n.find_first_not_of("0123456789") != std::string_view::npos)
		return std::nullopt;
	int v = wb::parse_number<int>(n).value_or(0);  /* (six digits at most: checked) */
	if (percent)
		v = size * std::min(v, 100) / 100;
	return far ? start + size - window - v : start + v;
}

bool position_spec_ok(std::string_view spec) {
	return resolve_position(spec, 0, 100, 0).has_value();
}

std::optional<PlacedAt> place_in_area(std::string_view x_spec, std::string_view y_spec, int w,
		int h, int area_x, int area_y, int area_w, int area_h) {
	std::optional<int> x = resolve_position(x_spec, area_x, area_w, w);
	std::optional<int> y = resolve_position(y_spec, area_y, area_h, h);
	if (!x || !y)
		return std::nullopt;
	/* Inside the area (left and top first, for one bigger than it). */
	return PlacedAt{std::max(area_x, std::min(*x, area_x + area_w - w)),
			std::max(area_y, std::min(*y, area_y + area_h - h))};
}

std::optional<size_t> rule_monitor(const std::vector<MonitorPlace> &monitors,
		std::string_view spec) {
	for (size_t i = 0; i < monitors.size(); ++i)
		if (monitors[i].name == spec)
			return i;
	int want = spec == "primary" ? 1 : 0;
	if (want == 0 && !spec.empty() && spec.find_first_not_of("0123456789") == std::string_view::npos)
		want = wb::parse_number<int>(spec.substr(0, 6)).value_or(0);
	if (want < 1 || static_cast<size_t>(want) > monitors.size())
		return std::nullopt;
	std::vector<size_t> order(monitors.size());
	for (size_t i = 0; i < order.size(); ++i)
		order[i] = i;
	std::ranges::stable_sort(order, [&monitors](size_t a, size_t b) {
		return monitors[a].x != monitors[b].x ? monitors[a].x < monitors[b].x
				: monitors[a].y < monitors[b].y;
	});
	return order[static_cast<size_t>(want - 1)];
}

std::vector<std::string> app_rule_effects(const AppRule &r) {
	std::vector<std::string> out;
	auto num = [](int n) { return std::to_string(n); };
	if (r.desktop)
		out.push_back(*r.desktop == AppRule::kAllDesktops ? "On every desktop"
				: "On desktop " + num(r.desktop->number()));
	if (r.fullscreen)
		out.push_back(*r.fullscreen ? "Full screen" : "Not full screen");
	if (r.maximized)
		out.push_back(*r.maximized ? "Maximized" : "Not maximized");
	if (r.iconic)
		out.push_back(*r.iconic ? "Starts minimized" : "Not minimized");
	if (r.keep_private)
		out.push_back(*r.keep_private ? "Kept from assistants' captures"
				: "Assistants may capture it (over the app's own wish)");
	if (r.x || r.y || !r.x_spec.empty() || !r.y_spec.empty())
		out.push_back("At " + (r.x ? num(*r.x) : !r.x_spec.empty() ? r.x_spec : std::string("auto")) +
				", " + (r.y ? num(*r.y) : !r.y_spec.empty() ? r.y_spec : std::string("auto")));
	if (!r.monitor.empty())
		out.push_back(r.monitor == "mouse" ? std::string("On the monitor with the pointer")
				: r.monitor == "active" ? std::string("On the focused window's monitor")
				: r.monitor == "primary" ? std::string("On the first monitor")
				: r.monitor.find_first_not_of("0123456789") == std::string::npos
				? "On monitor " + r.monitor : "On " + r.monitor);
	if (r.width || r.height)
		out.push_back((r.width ? num(*r.width) : std::string("auto")) + " \u00d7 " +
				(r.height ? num(*r.height) : std::string("auto")));
	if (r.decor)
		out.push_back(*r.decor ? "With title bar" : "No title bar");
	if (r.layer)
		out.push_back(*r.layer > 0 ? "Always on top" : *r.layer < 0 ? "Always below" : "Normal layer");
	if (r.focus)
		out.push_back(*r.focus ? "Focused when it opens" : "Not focused when it opens");
	return out;
}

}  // namespace wb
