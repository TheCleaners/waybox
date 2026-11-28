#ifndef WB_AGENT_LEVELS_HPP
#define WB_AGENT_LEVELS_HPP

/*
 * The levels the settings give tools (doc/agent-tools.md, "Sensitivity and
 * levels"): a preset ([Agent Tools] Preset=), then per sensitivity
 * ([Levels]), per provider ([Provider ID]) and per tool ([Tool ID NAME]
 * Level=), each over the one before.
 *
 * Two layers, as the spec has raises wait for the compositor's
 * confirmation:
 * - a distribution's settings (the system's) apply as they are;
 * - the user's apply only where they lower: each of their values is a cap
 *   on what the system's give. Raising one waits for the confirmed
 *   settings (until then it's ignored, and noted).
 * An unknown sensitivity is off, whatever is set. Pure; unit-tested.
 */
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "catalog.hpp"

namespace wb::agent {

class LevelSettings {
public:
	/* One file's text: the system's, or the user's (caps only). */
	void apply(std::string_view ini_text, bool system, std::vector<std::string> &notes);
	/* A tool's level. */
	Level level_for(const OfferedTool &t) const;
	const std::string &preset() const { return preset_; }

private:
	struct Layer {
		std::optional<std::string> preset;
		std::map<std::string, Level> sensitivity;
		std::map<std::string, std::map<std::string, Level>> provider;  /* id → sensitivity → */
		std::map<std::string, Level> tool;  /* "id\ntool" → */
	};
	std::string preset_ = "safe";
	Layer system_, user_;
	static Level in_layer(const Layer &l, const OfferedTool &t, Level start);
};

std::optional<Level> parse_level(std::string_view s);
const char *level_name(Level l);

}  // namespace wb::agent

#endif /* WB_AGENT_LEVELS_HPP */
