/*
 * The levels the settings give tools (levels.hpp).
 */
#include "levels.hpp"

#include <algorithm>

#include "waybox/ini_doc.hpp"

namespace wb::agent {

namespace {

const char *kSensitivities[] = {"read", "content", "act", "destroy", "exec", "capture", "input", "ui"};

bool known_sensitivity(const std::string &s) {
	return std::ranges::find(kSensitivities, s) != std::end(kSensitivities);
}

bool known_preset(const std::string &p) {
	return p == "safe" || p == "trusted" || p == "full";
}

}  // namespace

std::optional<Level> parse_level(std::string_view s) {
	if (s == "off")
		return Level::Off;
	if (s == "ask")
		return Level::Ask;
	if (s == "allow")
		return Level::Allow;
	return std::nullopt;
}

const char *level_name(Level l) {
	switch (l) {
	case Level::Off: return "off";
	case Level::Ask: return "ask";
	case Level::Allow: return "allow";
	}
	return "off";
}

void LevelSettings::apply(std::string_view text, bool system, std::vector<std::string> &notes) {
	auto doc = ini::Document::parse(text);
	Layer &layer = system ? system_ : user_;
	if (auto p = doc.get("Agent Tools", "Preset")) {
		if (known_preset(*p))
			layer.preset = *p;
		else
			notes.push_back("Preset=" + *p + ": not a preset (safe, trusted, full)");
	}
	for (const auto &[k, v] : doc.entries("Levels")) {
		auto l = parse_level(v);
		if (!known_sensitivity(k) || !l)
			notes.push_back("[Levels] " + k + "=" + v + ": not a sensitivity and level");
		else
			layer.sensitivity[k] = *l;
	}
	for (const std::string &section : doc.sections()) {
		if (section.starts_with("Provider ")) {
			std::string id = section.substr(9);
			for (const auto &[k, v] : doc.entries(section)) {
				if (!known_sensitivity(k))
					continue;  /* (State=, Pin=, Names=: the approval's, read elsewhere) */
				if (auto l = parse_level(v))
					layer.provider[id][k] = *l;
				else
					notes.push_back("[" + section + "] " + k + "=" + v + ": not a level");
			}
		} else if (section.starts_with("Tool ")) {
			std::string rest = section.substr(5);
			size_t sp = rest.find(' ');
			auto lv = doc.get(section, "Level");
			if (sp == std::string::npos || !lv) {
				notes.push_back("[" + section + "]: expected [Tool ID NAME] with Level=");
				continue;
			}
			if (auto l = parse_level(*lv))
				layer.tool[rest.substr(0, sp) + "\n" + rest.substr(sp + 1)] = *l;
			else
				notes.push_back("[" + section + "] Level=" + *lv + ": not a level");
		}
	}
	if (!system) {
		/* Noted now: each of these only ever lowers (a raise waits for the
		 * compositor's confirmation, with the confirmed settings). */
		if (user_.preset && *user_.preset != "safe")
			notes.push_back("Preset=" + *user_.preset + ": from the user's settings, applies only "
					"where it lowers, until raises can be confirmed");
	}
	preset_ = system_.preset.value_or("safe");
}

Level LevelSettings::in_layer(const Layer &l, const OfferedTool &t, Level start) {
	Level v = start;
	if (auto it = l.sensitivity.find(t.manifest.sensitivity); it != l.sensitivity.end())
		v = it->second;
	if (auto p = l.provider.find(t.provider); p != l.provider.end())
		if (auto it = p->second.find(t.manifest.sensitivity); it != p->second.end())
			v = it->second;
	if (auto it = l.tool.find(t.provider + "\n" + t.tool); it != l.tool.end())
		v = it->second;
	return v;
}

Level LevelSettings::level_for(const OfferedTool &t) const {
	if (!known_sensitivity(t.manifest.sensitivity))
		return Level::Off;  /* the most guarded */
	/* The system's, as they are. */
	Level sys = in_layer(system_, t, preset_level(system_.preset.value_or("safe"), t));
	/* The user's: caps. Their preset caps everything; each value of theirs
	 * caps where it applies. */
	Level v = sys;
	if (user_.preset)
		v = std::min(v, preset_level(*user_.preset, t));
	Layer caps = user_;
	Level capped = in_layer(caps, t, Level::Allow);
	return std::min(v, capped);
}

}  // namespace wb::agent
