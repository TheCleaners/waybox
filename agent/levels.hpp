#ifndef WB_AGENT_LEVELS_HPP
#define WB_AGENT_LEVELS_HPP

/*
 * The levels the settings give tools (doc/agent-tools.md, "Sensitivity and
 * levels"): a preset ([Agent Tools] Preset=), then per sensitivity
 * ([Levels]), per provider ([Provider ID]) and per tool ([Tool ID NAME]
 * Level=), each over the one before.
 *
 * Three inputs ("How raises wait for a confirmation"):
 * - a distribution's settings (the system's) apply as they are;
 * - the user's settings file, as written;
 * - the user's values as last confirmed (confirmed.ini, the hub's state).
 * The user's values in force are the confirmed ones. Each value the file
 * sets differently is taken at once, and becomes confirmed, when it lowers
 * whatever tool it could cover; otherwise it's a raise, unconfirmed, and
 * the confirmed value stays in force until the compositor's confirmation.
 * A confirmation applies exactly the values it showed.
 *
 * An unknown sensitivity is off, whatever is set. Pure; unit-tested.
 */
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "catalog.hpp"
#include "waybox/json.hpp"

namespace wb::agent {

/* A value the file raises: where (as the settings write it), the file's
 * value and the one in force ("" when unset: the default). */
struct Unconfirmed {
	std::string key, file_value, confirmed_value;
	bool operator==(const Unconfirmed &) const = default;
};

class LevelSettings {
public:
	/* One file's text: the system's (as they are), or the user's (as
	 * written, its lowerings confirmed, its raises waiting). */
	void apply(std::string_view ini_text, bool system, std::vector<std::string> &notes);
	/* The user's values as last confirmed (before the user's file; a
	 * missing file is read as empty: it sets nothing). */
	void set_confirmed(std::string_view ini_text, std::vector<std::string> &notes);
	/* A tool's level, by the values in force; `profile` (a binding's: safe,
	 * trusted or full) in place of the preset, the settings' values still
	 * over it. */
	Level level_for(const OfferedTool &t, const std::string &profile = {}) const;
	/* The preset in force. */
	const std::string &preset() const { return preset_; }

	/* The file's raises, waiting for a confirmation. */
	const std::vector<Unconfirmed> &unconfirmed() const { return unconfirmed_; }
	/* Confirmed: exactly these values (as unconfirmed() gave them), into
	 * the confirmed ones; then the file looked at again. Returns false,
	 * changing nothing, if one no longer applies to what's confirmed
	 * (its confirmed value changed meanwhile). */
	bool confirm(const std::vector<Unconfirmed> &shown);
	/* The confirmed values, as confirmed.ini's text. */
	std::string confirmed_text() const;
	/* A key as the settings write it: "Preset", "[Levels] exec",
	 * "[Provider ID] exec", "[Tool ID NAME]" (its Level). */
	static std::string shown_key(const std::string &key);

private:
	/* A key: "preset", "levels\nS", "provider\nID\nS", "tool\nID\nNAME". */
	/* (ordered: raises are reconciled in key order, and confirmed.ini is
	 * written in it) */
	using Flat = std::map<std::string, std::string>;
	struct Layer {
		std::optional<std::string> preset;
		std::unordered_map<std::string, Level> sensitivity;
		std::unordered_map<std::string, std::unordered_map<std::string, Level>> provider;  /* id → sensitivity → */
		std::unordered_map<std::string, Level> tool;  /* "id\ntool" → */
	};
	Layer system_;
	std::optional<Flat> file_;  /* (not read yet: nothing to reconcile) */
	Flat confirmed_;
	std::vector<Unconfirmed> unconfirmed_;
	std::string preset_ = "safe";
	Layer user_in_force_;

	static Flat flat(std::string_view text, const char *where, std::vector<std::string> &notes);
	static Layer layer(const Flat &f);
	static Level in_layer(const Layer &l, const OfferedTool &t, Level start);
	Level level_with(const Layer &user, const OfferedTool &t, const std::string &profile = {}) const;
	bool raises(const Flat &from, const Flat &to) const;
	void reconcile();
};

/* A connection's own caps (its handshake's "lower"): by sensitivity, or by
 * a tool's name as agents see it. They only lower. */
class LevelCaps {
public:
	/* `level`, no higher than the caps allow. */
	Level cap(const OfferedTool &t, Level level) const;
	/* Off by a cap: nothing gives it back (a window grant neither). */
	bool off(const OfferedTool &t) const { return cap(t, Level::Allow) == Level::Off; }
	bool empty() const { return sensitivity_.empty() && tool_.empty(); }
	/* From {"exec": "off", "waybar__media_next": "ask"}; nothing, and `why`,
	 * at a key that's neither a sensitivity nor a tool `known`, or a value
	 * that isn't a level: a cap that can't be applied isn't passed over. */
	static std::optional<LevelCaps> read(const json::Object &lower,
			const std::function<bool(const std::string &name)> &known, std::string *why);

private:
	std::unordered_map<std::string, Level> sensitivity_, tool_;
};

std::optional<Level> parse_level(std::string_view s);
const char *level_name(Level l);

}  // namespace wb::agent

#endif /* WB_AGENT_LEVELS_HPP */
