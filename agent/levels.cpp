/*
 * The levels the settings give tools (levels.hpp).
 */
#include "levels.hpp"

#include <algorithm>
#include <set>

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

std::vector<std::string> split(const std::string &key) {
	std::vector<std::string> parts;
	size_t start = 0;
	for (size_t nl; (nl = key.find('\n', start)) != std::string::npos; start = nl + 1)
		parts.push_back(key.substr(start, nl - start));
	parts.push_back(key.substr(start));
	return parts;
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

Level LevelCaps::cap(const OfferedTool &t, Level level) const {
	if (auto it = sensitivity_.find(t.manifest.sensitivity); it != sensitivity_.end())
		level = std::min(level, it->second);
	if (auto it = tool_.find(t.name); it != tool_.end())
		level = std::min(level, it->second);
	return level;
}

std::optional<LevelCaps> LevelCaps::read(const json::Object &lower,
		const std::function<bool(const std::string &name)> &known, std::string *why) {
	LevelCaps c;
	for (const auto &[k, v] : lower) {
		auto level = v.string() != nullptr ? parse_level(*v.string()) : std::nullopt;
		if (!level) {
			*why = "\"lower\": " + k + "=" + (v.string() != nullptr ? *v.string() : json::dump(v)) +
					": not a level (off, ask or allow)";
			return std::nullopt;
		}
		if (known_sensitivity(k)) {
			c.sensitivity_[k] = *level;
		} else if (known(k)) {
			c.tool_[k] = *level;
		} else {
			*why = "\"lower\": " + k + ": neither a sensitivity (read, content, act, destroy, exec, capture, "
					"input, ui) nor the name of a tool here (as assistants see it: waybar__media_next)";
			return std::nullopt;
		}
	}
	return c;
}

LevelSettings::Flat LevelSettings::flat(std::string_view text, const char *where,
		std::vector<std::string> &notes) {
	auto doc = ini::Document::parse(text);
	Flat f;
	auto note = [&](const std::string &n) { notes.push_back(std::string(where) + n); };
	if (auto p = doc.get("Agent Tools", "Preset")) {
		if (known_preset(*p))
			f["preset"] = *p;
		else
			note("Preset=" + *p + ": not a preset (safe, trusted, full)");
	}
	for (const auto &[k, v] : doc.entries("Levels")) {
		if (!known_sensitivity(k) || !parse_level(v))
			note("[Levels] " + k + "=" + v + ": not a sensitivity and level");
		else
			f["levels\n" + k] = v;
	}
	for (const std::string &section : doc.sections()) {
		if (section.starts_with("Provider ")) {
			std::string id = section.substr(9);
			for (const auto &[k, v] : doc.entries(section)) {
				if (!known_sensitivity(k))
					continue;  /* (State=, Pin=, Names=: the approval's, read elsewhere) */
				if (parse_level(v))
					f["provider\n" + id + "\n" + k] = v;
				else
					note("[" + section + "] " + k + "=" + v + ": not a level");
			}
		} else if (section.starts_with("Tool ")) {
			std::string rest = section.substr(5);
			size_t sp = rest.find(' ');
			auto lv = doc.get(section, "Level");
			if (sp == std::string::npos || !lv) {
				note("[" + section + "]: expected [Tool ID NAME] with Level=");
				continue;
			}
			if (parse_level(*lv))
				f["tool\n" + rest.substr(0, sp) + "\n" + rest.substr(sp + 1)] = *lv;
			else
				note("[" + section + "] Level=" + *lv + ": not a level");
		}
	}
	return f;
}

LevelSettings::Layer LevelSettings::layer(const Flat &f) {
	Layer l;
	for (const auto &[key, v] : f) {
		auto p = split(key);
		if (p[0] == "preset")
			l.preset = v;
		else if (p[0] == "levels" && p.size() == 2)
			l.sensitivity[p[1]] = *parse_level(v);
		else if (p[0] == "provider" && p.size() == 3)
			l.provider[p[1]][p[2]] = *parse_level(v);
		else if (p[0] == "tool" && p.size() == 3)
			l.tool[p[1] + "\n" + p[2]] = *parse_level(v);
	}
	return l;
}

std::string LevelSettings::shown_key(const std::string &key) {
	auto p = split(key);
	if (p[0] == "preset")
		return "Preset";
	if (p[0] == "levels" && p.size() == 2)
		return "[Levels] " + p[1];
	if (p[0] == "provider" && p.size() == 3)
		return "[Provider " + p[1] + "] " + p[2];
	if (p[0] == "tool" && p.size() == 3)
		return "[Tool " + p[1] + " " + p[2] + "]";
	return key;
}

void LevelSettings::apply(std::string_view text, bool system, std::vector<std::string> &notes) {
	if (system) {
		Flat f = flat(text, "", notes);
		Layer l = layer(f);
		/* Over the system folders before it: key by key. */
		if (l.preset)
			system_.preset = l.preset;
		for (auto &[k, v] : l.sensitivity)
			system_.sensitivity[k] = v;
		for (auto &[id, m] : l.provider)
			for (auto &[k, v] : m)
				system_.provider[id][k] = v;
		for (auto &[k, v] : l.tool)
			system_.tool[k] = v;
	} else {
		file_ = flat(text, "", notes);
	}
	reconcile();
	if (!system)
		for (const Unconfirmed &u : unconfirmed_)
			notes.push_back(shown_key(u.key) + (u.file_value.empty() ? " unset" : "=" + u.file_value) +
					": a raise, waiting for the "
					"compositor's confirmation (" +
					(u.confirmed_value.empty() ? "the default" : u.confirmed_value) + " meanwhile)");
}

void LevelSettings::set_confirmed(std::string_view text, std::vector<std::string> &notes) {
	confirmed_ = flat(text, "confirmed values: ", notes);
	reconcile();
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

/* The preset (the user's, else the system's), the system's values over it,
 * then the user's. */
Level LevelSettings::level_with(const Layer &user, const OfferedTool &t,
		const std::string &profile) const {
	if (!known_sensitivity(t.manifest.sensitivity))
		return Level::Off;  /* the most guarded */
	std::string preset = known_preset(profile) ? profile
			: user.preset.value_or(system_.preset.value_or("safe"));
	return in_layer(user, t, in_layer(system_, t, preset_level(preset, t)));
}

Level LevelSettings::level_for(const OfferedTool &t, const std::string &profile) const {
	return level_with(user_in_force_, t, profile);
}

/* Whether going from one set of the user's values to another raises any
 * tool's level: tried on every tool they could cover (any provider, the
 * ones named, the compositor's or not; any tool, the ones named; every
 * sensitivity), whether it's in the catalog now or not. */
bool LevelSettings::raises(const Flat &from, const Flat &to) const {
	std::set<std::string> providers = {"\x01"};
	std::set<std::pair<std::string, std::string>> tools;
	for (const Flat *f : {&from, &to})
		for (const auto &[key, v] : *f) {
			auto p = split(key);
			if (p[0] == "provider" && p.size() == 3)
				providers.insert(p[1]);
			if (p[0] == "tool" && p.size() == 3) {
				providers.insert(p[1]);
				tools.insert({p[1], p[2]});
			}
		}
	Layer a = layer(from), b = layer(to);
	OfferedTool t;
	auto check = [&]() {
		for (bool compositor : {false, true}) {
			t.compositor = compositor;
			for (const char *s : kSensitivities) {
				t.manifest.sensitivity = s;
				if (level_with(b, t) > level_with(a, t))
					return true;
			}
		}
		return false;
	};
	for (const std::string &p : providers) {
		t.provider = p;
		/* (any tool, and the names a preset treats apart) */
		for (const char *name : {"\x01", "window_titles"}) {
			t.tool = name;
			if (check())
				return true;
		}
	}
	for (const auto &[p, name] : tools) {
		t.provider = p;
		t.tool = name;
		if (check())
			return true;
	}
	return false;
}

/* Key by key (in a set order), each of the file's differences tried alone
 * on what's confirmed so far: taken if it doesn't raise, else waiting. */
void LevelSettings::reconcile() {
	unconfirmed_.clear();
	std::set<std::string> keys;
	const Flat file = file_ ? *file_ : confirmed_;  /* (not read: as confirmed; a copy) */
	for (const Flat *f : {&file, static_cast<const Flat *>(&confirmed_)})
		for (const auto &[k, v] : *f)
			keys.insert(k);
	for (const std::string &k : keys) {
		auto fv = file.find(k);
		auto cv = confirmed_.find(k);
		std::string want = fv != file.end() ? fv->second : "";
		std::string have = cv != confirmed_.end() ? cv->second : "";
		if (want == have)
			continue;
		Flat trial = confirmed_;
		if (want.empty())
			trial.erase(k);
		else
			trial[k] = want;
		if (raises(confirmed_, trial))
			unconfirmed_.push_back({k, want, have});
		else
			confirmed_ = std::move(trial);
	}
	user_in_force_ = layer(confirmed_);
	preset_ = user_in_force_.preset.value_or(system_.preset.value_or("safe"));
}

bool LevelSettings::confirm(const std::vector<Unconfirmed> &shown) {
	for (const Unconfirmed &u : shown) {
		auto cv = confirmed_.find(u.key);
		if ((cv != confirmed_.end() ? cv->second : "") != u.confirmed_value)
			return false;
	}
	for (const Unconfirmed &u : shown) {
		if (u.file_value.empty())
			confirmed_.erase(u.key);
		else
			confirmed_[u.key] = u.file_value;
	}
	reconcile();
	return true;
}

std::string LevelSettings::confirmed_text() const {
	ini::Document doc = ini::Document::parse(
			"# The agent tools settings as last confirmed: written by the hub, read\n"
			"# before the settings file (raises in that file wait for the\n"
			"# compositor's confirmation).\n");
	for (const auto &[key, v] : confirmed_) {
		auto p = split(key);
		if (p[0] == "preset")
			doc.set("Agent Tools", "Preset", v);
		else if (p[0] == "levels")
			doc.set("Levels", p[1], v);
		else if (p[0] == "provider")
			doc.set("Provider " + p[1], p[2], v);
		else if (p[0] == "tool")
			doc.set("Tool " + p[1] + " " + p[2], "Level", v);
	}
	return doc.text();
}

}  // namespace wb::agent
