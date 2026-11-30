#ifndef WB_AGENT_DBUS_TOOLS_HPP
#define WB_AGENT_DBUS_TOOLS_HPP

/*
 * waybox-dbus-tools (doc/agent-tools.md, "Providers for a class of
 * programs"): tools generated from what programs already publish on the
 * session bus, their D-Bus interfaces as introspection describes them, for
 * the interfaces the user turns on. Nothing about any one interface is
 * written here: a member's sensitivity is the user's setting, else the
 * program's own annotation (org.freedesktop.AgentTools.Sensitivity, a
 * hint, taken only where it's stricter: a program can't lower its own
 * guard), else the most careful default (a method: destroy, asked about
 * under every profile; reading properties: content).
 *
 * This part turns an interface's introspection into tools, D-Bus values
 * into JSON and back, and the tools into the provider's manifest; GIO's
 * introspection parser, no I/O. Unit-tested.
 */
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <gio/gio.h>

#include "waybox/json.hpp"

namespace wb::agent::dbus {

/* The annotation a program may put on its own methods and properties. */
inline constexpr const char *kSensitivityAnnotation = "org.freedesktop.AgentTools.Sensitivity";
inline constexpr const char *kDescriptionAnnotation = "org.freedesktop.AgentTools.Description";

/* What the user said of an interface (dbus.ini's [Interface NAME]):
 * turned on, and a sensitivity per member they changed. */
struct InterfaceSettings {
	std::map<std::string, std::string> sensitivity;  /* member → sensitivity */
};

/* A tool made from an interface. */
struct Tool {
	std::string name;         /* as agents see it, past the provider's prefix */
	std::string interface, member;
	enum class Kind { List, Get, Call } kind = Kind::Call;
	std::string sensitivity, description;
	/* The program's own hint, where it's below the careful default: not
	 * taken (a program can't lower its own guard), only shown, for the
	 * user to take in dbus.ini. */
	std::string suggested;
	json::Object input_schema;
	std::vector<std::string> arg_names, arg_signatures;  /* a call's, in order */
};

/* The JSON schema for a D-Bus type signature; nullopt if it isn't one a
 * tool's arguments can carry (structs, variants inside arrays...). */
std::optional<json::Object> schema_for(std::string_view signature);

/* A JSON value as a D-Bus value of `signature` (floating); nullptr and
 * `why` if it doesn't fit. */
GVariant *variant_from(const json::Value &v, std::string_view signature, std::string *why);
/* A D-Bus value as JSON (object paths and strings as strings, byte arrays
 * as arrays of numbers, dictionaries as objects). */
json::Value json_from(GVariant *v);

/* "PlayPause" → "play_pause"; "org.mpris.MediaPlayer2.Player" →
 * "mediaplayer2_player" (its last two parts). */
std::string snake_case(std::string_view name);
std::string interface_prefix(std::string_view interface);

/* The tools for an interface: list_PREFIX (which programs provide it,
 * read), get_PREFIX (its readable properties), PREFIX_METHOD for each
 * method whose arguments a tool can carry (`skipped` the others). */
std::vector<Tool> tools_for(const GDBusInterfaceInfo *info, const InterfaceSettings &settings,
		std::vector<std::string> *skipped = nullptr);

/* The provider's manifest for these tools (its Exec, its tools' sections). */
std::string manifest_text(const std::string &exec, const std::vector<Tool> &tools);
/* The tool's definition, as tools/list gives it. */
json::Object definition(const Tool &t);

}  // namespace wb::agent::dbus

#endif /* WB_AGENT_DBUS_TOOLS_HPP */
