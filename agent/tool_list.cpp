/* How many tools an agent sees (tool_list.hpp). */
#include "tool_list.hpp"

#include <algorithm>
#include <cctype>

#include "desktop_tools.hpp"
#include "ui_tools.hpp"
#include "waybox/ini_doc.hpp"

namespace wb::agent {

namespace {

std::string trim(std::string_view s) {
	size_t b = s.find_first_not_of(" \t"), e = s.find_last_not_of(" \t");
	return b == std::string_view::npos ? std::string() : std::string(s.substr(b, e - b + 1));
}

std::string lower(std::string_view s) {
	std::string out(s);
	for (char &c : out)
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	return out;
}

std::string title_of(const OfferedTool &t) {
	if (auto it = t.manifest.titles.find(""); it != t.manifest.titles.end())
		return it->second;
	auto it = t.definition.find("title");
	return it != t.definition.end() && it->second.string() != nullptr ? *it->second.string() : std::string();
}

json::Object text_prop(const char *description, double max) {
	return json::Object{{"type", "string"}, {"description", description}, {"maxLength", max}};
}

}  // namespace

bool gateway_tool(std::string_view name) {
	return name == kSearchTool || name == kDescribeTool || name == kCallTool;
}

void ListSettings::apply(std::string_view ini_text, std::vector<std::string> &notes) {
	auto doc = ini::Document::parse(ini_text);
	for (const std::string &section : doc.sections()) {
		if (!section.starts_with("Profile "))
			continue;
		auto raw = doc.get(section, "List");
		if (!raw)
			continue;
		std::string profile = trim(std::string_view(section).substr(8));
		ListChoice c;
		std::string v = trim(*raw);
		size_t at = 0;
		while (at <= v.size()) {
			size_t end = v.find(';', at);
			if (end == std::string::npos)
				end = v.size();
			std::string one = trim(std::string_view(v).substr(at, end - at));
			at = end + 1;
			if (one.empty() || one == "first")
				continue;
			if (one == "all")
				c.all = true;
			else if (one.find_first_of(" \t/") != std::string::npos)
				notes.push_back("[" + section + "] List: " + one + " isn't a provider's Id (first, all, or Ids)");
			else if (std::ranges::find(c.ids, one) == c.ids.end())
				c.ids.push_back(one);
		}
		/* (empty: the first layer, over a distribution's) */
		profiles[profile] = std::move(c);
	}
}

ListChoice ListSettings::for_profile(const std::string &profile) const {
	auto it = profiles.find(profile);
	return it != profiles.end() ? it->second : ListChoice{};
}

Listing list_for(const std::vector<const OfferedTool *> &allowed, const ListChoice &choice, size_t cap) {
	/* The order tools are listed in, while the cap allows: the first layer,
	 * then the providers named (in their order), then with "all" the rest
	 * (by provider Id; each one's in its own order). */
	std::vector<size_t> wanted;
	std::vector<bool> taken(allowed.size(), false);
	auto take = [&](auto &&pred) {
		for (size_t i = 0; i < allowed.size(); ++i)
			if (!taken[i] && pred(*allowed[i])) {
				taken[i] = true;
				wanted.push_back(i);
			}
	};
	take([](const OfferedTool &t) { return t.compositor; });
	take([](const OfferedTool &t) { return t.provider == kDesktopProvider; });
	take([](const OfferedTool &t) { return t.provider == kUiProvider; });
	for (const std::string &id : choice.ids)
		take([&id](const OfferedTool &t) { return t.provider == id; });
	if (choice.all) {
		std::vector<std::string> ids;
		for (size_t i = 0; i < allowed.size(); ++i)
			if (!taken[i] && std::ranges::find(ids, allowed[i]->provider) == ids.end())
				ids.push_back(allowed[i]->provider);
		std::ranges::sort(ids);
		for (const std::string &id : ids)
			take([&id](const OfferedTool &t) { return t.provider == id; });
	}
	Listing l;
	if (wanted.size() == allowed.size() && wanted.size() <= cap) {
		l.listed = std::move(wanted);
		return l;
	}
	/* Some left to the gateway: its tools listed, within the cap. */
	l.gateway = true;
	size_t room = cap > 3 ? cap - 3 : 0;
	if (wanted.size() > room)
		wanted.resize(room);
	l.listed = std::move(wanted);
	l.left = allowed.size() - l.listed.size();
	return l;
}

json::Array gateway_definitions() {
	auto tool = [](std::string_view name, const char *title, const char *description, json::Object props,
			json::Array required) {
		json::Object schema{{"type", "object"}, {"properties", std::move(props)}, {"additionalProperties", false}};
		if (!required.empty())
			schema["required"] = std::move(required);
		return json::Object{
			{"name", std::string(name)},
			{"title", title},
			{"description", description},
			{"inputSchema", std::move(schema)},
			{"annotations", json::Object{{"readOnlyHint", name != kCallTool}, {"openWorldHint", false}}},
		};
	};
	return json::Array{
		tool(kSearchTool, "Find the desktop's tools",
				"Finds the desktop's tools that aren't listed (and those that are): their names "
				"and what each does, by words in their names or descriptions. Describe one with "
				"tools__describe, call it with tools__call.",
				json::Object{
					{"query", text_prop("Words to look for (any case); empty: every tool", 200)},
					{"limit", json::Object{{"type", "integer"}, {"minimum", 1.0}, {"maximum", 50.0},
							{"description", "The most tools to return (default 10)"}}},
				}, json::Array{}),
		tool(kDescribeTool, "Describe a tool",
				"A tool's whole definition, its arguments' schema included, as tools/list would "
				"give it.",
				json::Object{{"name", text_prop("The tool's name, as search gave it", 100)}},
				json::Array{"name"}),
		tool(kCallTool, "Call a tool",
				"Calls a tool by name with its arguments: the call is that tool's own, asked "
				"about, limited and recorded as it is (this grants nothing).",
				json::Object{
					{"name", text_prop("The tool's name, as search gave it", 100)},
					{"arguments", json::Object{{"type", "object"},
							{"description", "Its arguments, as its schema says"}}},
				}, json::Array{"name"}),
	};
}

std::vector<size_t> search_tools(const std::vector<const OfferedTool *> &allowed, std::string_view query,
		size_t limit, size_t *matched) {
	std::vector<std::string> words;
	std::string q = lower(query);
	for (size_t at = 0; at < q.size();) {
		size_t b = q.find_first_not_of(" \t\n", at);
		if (b == std::string::npos)
			break;
		size_t e = q.find_first_of(" \t\n", b);
		words.push_back(q.substr(b, e == std::string::npos ? std::string::npos : e - b));
		at = e == std::string::npos ? q.size() : e;
	}
	struct Hit {
		size_t i;
		int words, in_name;
	};
	std::vector<Hit> hits;
	for (size_t i = 0; i < allowed.size(); ++i) {
		const OfferedTool &t = *allowed[i];
		std::string name = lower(t.name), text = lower(title_of(t) + "\n" + t.manifest.description);
		Hit h{i, 0, 0};
		for (const std::string &w : words) {
			bool n = name.find(w) != std::string::npos;
			if (n || text.find(w) != std::string::npos)
				++h.words;
			h.in_name += n;
		}
		if (words.empty() || h.words > 0)
			hits.push_back(h);
	}
	std::ranges::stable_sort(hits, [](const Hit &a, const Hit &b) {
		return a.words != b.words ? a.words > b.words : a.in_name > b.in_name;
	});
	if (matched != nullptr)
		*matched = hits.size();
	std::vector<size_t> out;
	for (const Hit &h : hits) {
		if (out.size() >= limit)
			break;
		out.push_back(h.i);
	}
	return out;
}

std::string short_description(const std::string &description) {
	std::string s = description.substr(0, description.find('\n'));
	if (s.size() > 200) {
		size_t cut = 200;
		while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
			--cut;
		s = s.substr(0, cut) + "…";
	}
	return s;
}

}  // namespace wb::agent
