#ifndef WB_AGENT_MEDIA_TOOLS_HPP
#define WB_AGENT_MEDIA_TOOLS_HPP

/*
 * waybox-media-tools (doc/agent-tools.md, "Providers for a class of
 * programs"): every media player's tools at once, through the interface
 * they all implement (MPRIS, org.mpris.MediaPlayer2), so no player needs a
 * provider of its own. The pure part: the tools as agents get them, which
 * player a call means, and what's answered. Unit-tested; media_main.cpp
 * reads the players from D-Bus.
 */
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "waybox/json.hpp"

namespace wb::agent::media {

/* A player, as its MPRIS interfaces say (the player's own say: untrusted). */
struct Player {
	std::string bus;       /* org.mpris.MediaPlayer2.NAME[.instance] */
	std::string identity;  /* its Identity ("VLC media player") */
	std::string status;    /* Playing, Paused, Stopped */
	std::string title, album;
	std::vector<std::string> artists;
	int64_t length_us = -1, position_us = -1;  /* (-1: not said) */
	bool can_control = true, can_next = true, can_previous = true;
};

/* The short name agents use for it: its bus name past the prefix
 * ("vlc", "firefox.instance_1_84"). */
std::string short_name(const Player &p);

/* The tools, as tools/list gives them. */
json::Array tool_definitions();

/* Which player a call means: the one named (its short name, or its
 * Identity, case ignored), or with none named the one playing, else the
 * one paused, else the first. nullopt and `why` if none fits. */
std::optional<size_t> pick(const std::vector<Player> &players, const std::string &named,
		std::string *why);

/* The answers: a text for the model, and the same as structuredContent. */
json::Object players_result(const std::vector<Player> &players);
json::Object now_playing_result(const Player &p);

/* The MPRIS method a control tool calls ("play_pause" -> "PlayPause"), or
 * "" for a tool that isn't one; `why` when the player says it can't. */
std::string control_method(const std::string &tool, const Player &p, std::string *why);

}  // namespace wb::agent::media

#endif /* WB_AGENT_MEDIA_TOOLS_HPP */
