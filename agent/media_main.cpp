/*
 * waybox-media-tools: the tools of every media player at once, through
 * MPRIS (org.mpris.MediaPlayer2) on the session bus: an activated provider
 * (its manifest org.waybox.Media.ini), MCP on stdin and stdout. Players are
 * read afresh for each call, without blocking (a hung one answers nothing
 * within kTimeoutMs, and is left out). The pure part: media_tools.cpp.
 */
#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>

#include <gio/gio.h>

#include "media_tools.hpp"
#include "provider_stdio.hpp"
#include "waybox/glib_ptr.hpp"

namespace media = wb::agent::media;
namespace json = wb::json;

namespace {

constexpr int kTimeoutMs = 1500;
constexpr std::string_view kPrefix = "org.mpris.MediaPlayer2.";
constexpr const char *kPath = "/org/mpris/MediaPlayer2";

GDBusConnection *bus = nullptr;
wb::agent::StdioProvider *provider = nullptr;

/* The players read, then `done` with them (in their bus names' order). */
struct Gather {
	std::vector<media::Player> players;
	int pending = 0;
	std::function<void(std::vector<media::Player>)> done;
};

void finish_one(const std::shared_ptr<Gather> &g) {
	if (--g->pending > 0)
		return;
	/* (one that answered nothing at all: left out) */
	std::erase_if(g->players, [](const media::Player &p) { return p.identity.empty() && p.status.empty(); });
	g->done(std::move(g->players));
}

void read_root(media::Player &p, GVariant *props) {
	if (wb::GVariantPtr v{g_variant_lookup_value(props, "Identity", G_VARIANT_TYPE_STRING)})
		p.identity = g_variant_get_string(v.get(), nullptr);
}

void read_player(media::Player &p, GVariant *props) {
	if (wb::GVariantPtr v{g_variant_lookup_value(props, "PlaybackStatus", G_VARIANT_TYPE_STRING)})
		p.status = g_variant_get_string(v.get(), nullptr);
	if (wb::GVariantPtr v{g_variant_lookup_value(props, "Position", G_VARIANT_TYPE_INT64)})
		p.position_us = g_variant_get_int64(v.get());
	auto flag = [&](const char *name, bool &out) {
		if (wb::GVariantPtr v{g_variant_lookup_value(props, name, G_VARIANT_TYPE_BOOLEAN)})
			out = g_variant_get_boolean(v.get());
	};
	flag("CanControl", p.can_control);
	flag("CanGoNext", p.can_next);
	flag("CanGoPrevious", p.can_previous);
	wb::GVariantPtr meta{g_variant_lookup_value(props, "Metadata", G_VARIANT_TYPE_VARDICT)};
	if (!meta)
		return;
	if (wb::GVariantPtr v{g_variant_lookup_value(meta.get(), "xesam:title", G_VARIANT_TYPE_STRING)})
		p.title = g_variant_get_string(v.get(), nullptr);
	if (wb::GVariantPtr v{g_variant_lookup_value(meta.get(), "xesam:album", G_VARIANT_TYPE_STRING)})
		p.album = g_variant_get_string(v.get(), nullptr);
	if (wb::GVariantPtr v{g_variant_lookup_value(meta.get(), "xesam:artist", G_VARIANT_TYPE_STRING_ARRAY)}) {
		GVariantIter it;
		g_variant_iter_init(&it, v.get());
		const char *a = nullptr;
		while (g_variant_iter_next(&it, "&s", &a))
			p.artists.emplace_back(a);
	}
	/* (players differ: x by the spec, some send t, or u) */
	if (wb::GVariantPtr v{g_variant_lookup_value(meta.get(), "mpris:length", nullptr)}) {
		if (g_variant_is_of_type(v.get(), G_VARIANT_TYPE_INT64))
			p.length_us = g_variant_get_int64(v.get());
		else if (g_variant_is_of_type(v.get(), G_VARIANT_TYPE_UINT64))
			p.length_us = static_cast<int64_t>(g_variant_get_uint64(v.get()));
	}
}

/* One GetAll of a player's interface; `read` takes its properties. */
void get_all(const std::shared_ptr<Gather> &g, size_t i, const char *iface,
		void (*read)(media::Player &, GVariant *)) {
	struct Ctx {
		std::shared_ptr<Gather> g;
		size_t i;
		void (*read)(media::Player &, GVariant *);
	};
	g_dbus_connection_call(bus, g->players[i].bus.c_str(), kPath, "org.freedesktop.DBus.Properties", "GetAll",
			g_variant_new("(s)", iface), G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, kTimeoutMs,
			nullptr, [](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<Ctx> c(static_cast<Ctx *>(d));
		wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr)};
		if (r) {
			wb::GVariantPtr props{g_variant_get_child_value(r.get(), 0)};
			c->read(c->g->players[c->i], props.get());
		}
		finish_one(c->g);
	}, new Ctx{g, i, read});
}

void read_players(std::function<void(std::vector<media::Player>)> done) {
	g_dbus_connection_call(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
			"ListNames", nullptr, G_VARIANT_TYPE("(as)"), G_DBUS_CALL_FLAGS_NONE, kTimeoutMs, nullptr,
			[](GObject *src, GAsyncResult *res, gpointer d) {
		std::unique_ptr<std::function<void(std::vector<media::Player>)>> done(
				static_cast<std::function<void(std::vector<media::Player>)> *>(d));
		auto g = std::make_shared<Gather>();
		g->done = std::move(*done);
		if (wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, nullptr)}) {
			wb::GVariantPtr names{g_variant_get_child_value(r.get(), 0)};
			GVariantIter it;
			g_variant_iter_init(&it, names.get());
			const char *n = nullptr;
			while (g_variant_iter_next(&it, "&s", &n))
				if (std::string_view(n).starts_with(kPrefix)) {
					media::Player p;
					p.bus = n;
					g->players.push_back(std::move(p));
				}
		}
		std::ranges::sort(g->players, {}, &media::Player::bus);
		if (g->players.empty()) {
			g->done({});
			return;
		}
		g->pending = static_cast<int>(g->players.size() * 2);
		for (size_t i = 0; i < g->players.size(); ++i) {
			get_all(g, i, "org.mpris.MediaPlayer2", read_root);
			get_all(g, i, "org.mpris.MediaPlayer2.Player", read_player);
		}
	}, new std::function<void(std::vector<media::Player>)>(std::move(done)));
}

json::Object tool_error(const std::string &text) {
	return json::Object{{"content", json::Array{json::Object{{"type", "text"}, {"text", text}}}},
			{"isError", true}};
}

class MediaTools : public wb::agent::ToolSource {
public:
	json::Array list_tools() override { return media::tool_definitions(); }

	void call(wb::agent::McpServer &server, const json::Value &id, const std::string &name,
			const json::Object &args, const json::Object &) override {
		std::string named;
		if (auto it = args.find("player"); it != args.end() && it->second.string())
			named = *it->second.string();
		read_players([&server, id, name, named](std::vector<media::Player> players) {
			auto answer = [&](json::Object result) {
				server.complete(id, std::move(result));
				provider->flush();
			};
			if (name == "players")
				return answer(media::players_result(players));
			std::string why;
			auto at = media::pick(players, named, &why);
			if (!at)
				return answer(tool_error(why));
			const media::Player &p = players[*at];
			if (name == "now_playing")
				return answer(media::now_playing_result(p));
			std::string method = media::control_method(name, p, &why);
			if (method.empty())
				return answer(tool_error(why.empty() ? "no tool " + name : why));
			struct Ctx {
				wb::agent::McpServer *server;
				json::Value id;
				std::string done;
			};
			std::string text = name + ": " + media::short_name(p);
			g_dbus_connection_call(bus, p.bus.c_str(), kPath, "org.mpris.MediaPlayer2.Player", method.c_str(),
					nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, kTimeoutMs, nullptr,
					[](GObject *src, GAsyncResult *res, gpointer d) {
				std::unique_ptr<Ctx> c(static_cast<Ctx *>(d));
				wb::GErrorPtr err;
				wb::GVariantPtr r{g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, wb::out_ptr(err))};
				c->server->complete(c->id, r ? json::Object{{"content", json::Array{json::Object{
						{"type", "text"}, {"text", c->done}}}}}
						: tool_error(std::string("the player didn't do it: ") + err->message));
				provider->flush();
			}, new Ctx{&server, id, text});
		});
	}
};

}  // namespace

int main() {
	wb::GErrorPtr err;
	bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, wb::out_ptr(err));
	if (bus == nullptr) {
		std::fprintf(stderr, "waybox-media-tools: no session bus: %s\n", err->message);
		return 1;
	}
	MediaTools tools;
	wb::agent::StdioProvider p("waybox-media-tools", WB_MEDIA_TOOLS_VERSION, tools);
	provider = &p;
	int status = p.run();
	g_object_unref(bus);
	return status;
}
