/* The media players' tools (agent/media_tools.hpp): which player a call
 * means, and what's answered. */
#include "wb_test.hpp"
#include "../agent/media_tools.hpp"

using namespace wb::agent::media;

namespace {

Player player(const char *bus, const char *identity, const char *status) {
	Player p;
	p.bus = bus;
	p.identity = identity;
	p.status = status;
	return p;
}

}  // namespace

WB_TEST(media_pick) {
	std::vector<Player> ps{player("org.mpris.MediaPlayer2.vlc", "VLC media player", "Stopped"),
			player("org.mpris.MediaPlayer2.firefox.instance_1_9", "Firefox", "Paused"),
			player("org.mpris.MediaPlayer2.mpv", "mpv", "Playing")};
	std::string why;
	/* None named: the one playing, else the one paused, else the first. */
	WB_CHECK(pick(ps, "", &why) == 2u);
	ps[2].status = "Stopped";
	WB_CHECK(pick(ps, "", &why) == 1u);
	ps[1].status = "Stopped";
	WB_CHECK(pick(ps, "", &why) == 0u);
	/* Named: its short name or its Identity, case ignored. */
	WB_CHECK(pick(ps, "FIREFOX.instance_1_9", &why) == 1u);
	WB_CHECK(pick(ps, "vlc media player", &why) == 0u);
	WB_CHECK(!pick(ps, "spotify", &why) && why.find("spotify") != std::string::npos);
	WB_CHECK(!pick({}, "", &why) && why == "no media player is running");
	WB_CHECK(short_name(ps[1]) == "firefox.instance_1_9");
}

WB_TEST(media_results) {
	Player p = player("org.mpris.MediaPlayer2.mpv", "mpv", "Playing");
	p.title = "Song";
	p.artists = {"A", "B"};
	p.album = "Album";
	p.length_us = 245'000'000;
	p.position_us = 61'500'000;
	auto r = now_playing_result(p);
	const auto &text = (*r["content"].array())[0].str("text");
	WB_CHECK(text == "mpv: Playing · Song · A, B · Album · 1:01 / 4:05");
	WB_CHECK(r["structuredContent"].str("title") == "Song");
	WB_CHECK(*r["structuredContent"].get("length_s")->number() == 245);
	/* Nothing said of it: no length, no position. */
	auto bare = now_playing_result(player("org.mpris.MediaPlayer2.x", "", ""));
	WB_CHECK((*bare["content"].array())[0].str("text") == "x: Stopped");
	WB_CHECK(bare["structuredContent"].get("length_s") == nullptr);
	auto list = players_result({p});
	WB_CHECK((*list["content"].array())[0].str("text") == "mpv (mpv): Playing\n");
	WB_CHECK((*players_result({})["content"].array())[0].str("text") == "No media player is running.\n");
}

WB_TEST(media_controls) {
	Player p = player("org.mpris.MediaPlayer2.mpv", "mpv", "Playing");
	std::string why;
	WB_CHECK(control_method("play_pause", p, &why) == "PlayPause");
	WB_CHECK(control_method("next", p, &why) == "Next");
	p.can_next = false;
	WB_CHECK(control_method("next", p, &why).empty() && why == "mpv says it can't do that now");
	WB_CHECK(control_method("now_playing", p, &why).empty());
	/* Every tool takes no more than it declares. */
	for (const wb::json::Value &t : tool_definitions())
		WB_CHECK(t.get("inputSchema")->get("additionalProperties") != nullptr);
}
