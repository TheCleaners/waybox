#include "media_tools.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <string_view>

namespace wb::agent::media {

namespace {

constexpr std::string_view kPrefix = "org.mpris.MediaPlayer2.";

std::string lower(std::string s) {
	std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return s;
}

json::Object player_arg() {
	return json::Object{{"type", "string"},
			{"description", "The player, as players names it; left out: the one playing (else paused)"}};
}

json::Value tool(const char *name, const char *title, const char *description, bool with_player) {
	json::Object props;
	if (with_player)
		props["player"] = player_arg();
	return json::Object{{"name", name}, {"title", title}, {"description", description},
			{"inputSchema", json::Object{{"type", "object"}, {"properties", props},
					{"additionalProperties", false}}}};
}

std::string seconds(int64_t us) {
	int64_t s = us / 1000000;
	return s >= 3600 ? std::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
			: std::format("{}:{:02}", s / 60, s % 60);
}

}  // namespace

std::string short_name(const Player &p) {
	return p.bus.starts_with(kPrefix) ? p.bus.substr(kPrefix.size()) : p.bus;
}

json::Array tool_definitions() {
	return {
		tool("players", "List media players", "The media players running, and whether each plays", false),
		tool("now_playing", "What's playing", "What a media player plays: title, artists, album, "
				"length and position", true),
		tool("play_pause", "Play or pause", "Plays a media player, or pauses it if it plays", true),
		tool("next", "Next track", "Skips a media player to its next track", true),
		tool("previous", "Previous track", "Takes a media player back to its previous track", true),
	};
}

std::optional<size_t> pick(const std::vector<Player> &players, const std::string &named, std::string *why) {
	if (players.empty()) {
		*why = "no media player is running";
		return std::nullopt;
	}
	if (!named.empty()) {
		std::string want = lower(named);
		for (size_t i = 0; i < players.size(); ++i)
			if (lower(short_name(players[i])) == want || lower(players[i].identity) == want)
				return i;
		*why = "no player " + named + " (players lists them)";
		return std::nullopt;
	}
	for (const char *status : {"Playing", "Paused"})
		for (size_t i = 0; i < players.size(); ++i)
			if (players[i].status == status)
				return i;
	return 0;
}

json::Object players_result(const std::vector<Player> &players) {
	json::Array list;
	std::string text;
	for (const Player &p : players) {
		std::string status = p.status.empty() ? "Stopped" : p.status;
		list.push_back(json::Object{{"player", short_name(p)}, {"name", p.identity}, {"status", status}});
		text += std::format("{} ({}): {}\n", short_name(p), p.identity.empty() ? "?" : p.identity, status);
	}
	if (players.empty())
		text = "No media player is running.\n";
	return json::Object{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"structuredContent", json::Object{{"players", list}}}};
}

json::Object now_playing_result(const Player &p) {
	json::Array artists;
	std::string by;
	for (const std::string &a : p.artists) {
		artists.push_back(a);
		by += (by.empty() ? "" : ", ") + a;
	}
	std::string status = p.status.empty() ? "Stopped" : p.status;
	json::Object s{{"player", short_name(p)}, {"status", status}, {"title", p.title},
			{"artists", artists}, {"album", p.album}};
	std::string text = std::format("{}: {}", short_name(p), status);
	if (!p.title.empty())
		text += " · " + p.title;
	if (!by.empty())
		text += " · " + by;
	if (!p.album.empty())
		text += " · " + p.album;
	if (p.length_us >= 0) {
		s["length_s"] = static_cast<double>(p.length_us) / 1e6;
		text += " · " + (p.position_us >= 0 ? seconds(p.position_us) + " / " : "") + seconds(p.length_us);
	}
	if (p.position_us >= 0)
		s["position_s"] = static_cast<double>(p.position_us) / 1e6;
	return json::Object{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"structuredContent", s}};
}

std::string control_method(const std::string &tool, const Player &p, std::string *why) {
	auto can = [&](bool ok, const char *method) -> std::string {
		if (!ok)
			*why = short_name(p) + " says it can't do that now";
		return ok ? method : "";
	};
	if (tool == "play_pause")
		return can(p.can_control, "PlayPause");
	if (tool == "next")
		return can(p.can_control && p.can_next, "Next");
	if (tool == "previous")
		return can(p.can_control && p.can_previous, "Previous");
	return {};
}

}  // namespace wb::agent::media
