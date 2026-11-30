/* Tools generated from D-Bus interfaces (agent/dbus_tools.hpp): nothing
 * about any one interface known beforehand. */
#include "wb_test.hpp"
#include "../agent/dbus_tools.hpp"
#include "waybox/glib_ptr.hpp"

namespace dbus = wb::agent::dbus;

namespace {

constexpr const char *kXml = R"(<node>
<interface name="org.example.Thing.Player">
  <method name="PlayPause"/>
  <method name="OpenUri"><arg name="Uri" type="s" direction="in"/></method>
  <method name="Seek"><arg name="Offset" type="x" direction="in"/>
    <annotation name="org.freedesktop.AgentTools.Sensitivity" value="act"/>
    <annotation name="org.freedesktop.AgentTools.Description" value="Moves within the track"/></method>
  <method name="Odd"><arg name="v" type="v" direction="in"/></method>
  <method name="Wipe"><arg type="as" direction="in"/></method>
  <method name="Snap"><annotation name="org.freedesktop.AgentTools.Sensitivity" value="capture"/></method>
  <property name="PlaybackStatus" type="s" access="read"/>
</interface>
</node>)";

}  // namespace

WB_TEST(dbus_tools_from_introspection) {
	wb::GErrorPtr err;
	GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(kXml, wb::out_ptr(err));
	WB_CHECK(node != nullptr);
	dbus::InterfaceSettings settings;
	settings.sensitivity["Wipe"] = "act";  /* (the user's say) */
	std::vector<std::string> skipped;
	auto tools = dbus::tools_for(node->interfaces[0], settings, &skipped);
	std::vector<std::string> names;
	for (const auto &t : tools)
		names.push_back(t.name + ":" + t.sensitivity);
	/* list (read), get (content), each method: destroy unless said otherwise;
	 * the one with a variant argument left out. */
	/* (Seek's own "act" is lower than destroy: not taken, only suggested;
	 * the user's "act" for Wipe is) */
	WB_CHECK((names == std::vector<std::string>{"list_thing_player:read", "get_thing_player:content",
			"thing_player_play_pause:destroy", "thing_player_open_uri:destroy", "thing_player_seek:destroy",
			"thing_player_wipe:act", "thing_player_snap:capture"}));
	WB_CHECK(tools[4].suggested == "act" && tools[2].suggested.empty());
	/* A stricter hint is taken at once. */
	WB_CHECK(tools.back().name == "thing_player_snap" && tools.back().sensitivity == "capture");
	WB_CHECK(skipped.size() == 1 && skipped[0].find("Odd") != std::string::npos);
	WB_CHECK(tools[4].description == "Moves within the track");
	WB_CHECK(tools[3].description == "Calls OpenUri on org.example.Thing.Player");
	/* The arguments: typed, required, the unnamed one named. */
	WB_CHECK(tools[3].arg_names == std::vector<std::string>{"Uri"});
	WB_CHECK(tools[5].arg_names.size() == 1 && !tools[5].arg_names[0].empty());  /* (GLib names an unnamed one) */
	WB_CHECK(tools[4].input_schema["properties"].get("Offset")->str("type") == "integer");
	/* The manifest has them all, untrusted. */
	std::string m = dbus::manifest_text("/usr/libexec/waybox-dbus-tools", tools);
	WB_CHECK(m.find("[Tool thing_player_seek]\n# (the program suggests act: dbus.ini's Sensitivity.Seek= takes it)\n"
			"Sensitivity=destroy\n") != std::string::npos);
	WB_CHECK(m.find("Untrusted=yes") != std::string::npos && m.find("Mode=activated") != std::string::npos);
	g_dbus_node_info_unref(node);
}

WB_TEST(dbus_tools_names_and_values) {
	WB_CHECK(dbus::snake_case("PlayPause") == "play_pause");
	WB_CHECK(dbus::snake_case("GetURLFor") == "get_url_for");
	WB_CHECK(dbus::snake_case("CanGoNext2") == "can_go_next2");
	WB_CHECK(dbus::interface_prefix("org.mpris.MediaPlayer2.Player") == "media_player2_player");
	WB_CHECK(dbus::interface_prefix("Single") == "single");
	/* JSON to D-Bus: fits, or why not. */
	std::string why;
	wb::GVariantPtr v(g_variant_ref_sink(dbus::variant_from(wb::json::Value(5.0), "u", &why)));
	WB_CHECK(v && g_variant_get_uint32(v.get()) == 5);
	WB_CHECK(dbus::variant_from(wb::json::Value(-1.0), "u", &why) == nullptr && !why.empty());
	WB_CHECK(dbus::variant_from(wb::json::Value(1.5), "i", &why) == nullptr);
	WB_CHECK(dbus::variant_from(wb::json::Value(std::string("not a path")), "o", &why) == nullptr);
	wb::GVariantPtr arr(g_variant_ref_sink(dbus::variant_from(
			*wb::json::parse("[\"a\",\"b\"]"), "as", &why)));
	WB_CHECK(arr && g_variant_n_children(arr.get()) == 2);
	/* D-Bus to JSON: a dictionary as an object, a variant unwrapped. */
	wb::GVariantPtr d(g_variant_ref_sink(g_variant_new_parsed("{'Title': <'Song'>, 'Length': <int64 9>}")));
	auto j = dbus::json_from(d.get());
	WB_CHECK(j.str("Title") == "Song" && *j.get("Length")->number() == 9);
	WB_CHECK(!dbus::schema_for("v") && !dbus::schema_for("(ii)") && dbus::schema_for("a{sv}"));
}
