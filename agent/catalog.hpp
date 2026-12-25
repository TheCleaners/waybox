#ifndef WB_AGENT_CATALOG_HPP
#define WB_AGENT_CATALOG_HPP

/*
 * What the hub offers agents (doc/agent-tools.md: "The manifest",
 * "Naming", "Sensitivity and levels"), without I/O:
 * - a provider's manifest, read;
 * - its live tools merged with it: only tools the manifest declares, with
 *   the manifest's description and the annotations its sensitivity
 *   implies; a tool whose own hints contradict the manifest is refused;
 * - each tool's name as agents see it (`waybox__list_windows`);
 * - the level a preset gives a tool.
 * Another provider's definitions are pinned at its approval (providers.cpp)
 * and passed in as approved: agents get those, never the live ones; the
 * compositor's are taken as listed. Pure; unit-tested.
 */
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "waybox/json.hpp"

namespace wb::agent {

/* A text and its translations (Key[de]=…; "" the untranslated one). */
struct Localized {
	std::map<std::string, std::string> by_language;
	/* For a list of languages, most preferred first, as
	 * g_get_language_names() gives them ("de_DE.UTF-8", "de_DE", "de",
	 * "C"…): the first that has one; else the untranslated one ("" if
	 * there's none). */
	std::string for_(const std::vector<std::string> &languages) const;
	std::string untranslated() const;
};

struct ManifestTool {
	std::string sensitivity, description;
	Localized descriptions;  /* Description= and its translations */
	/* Title= and its translations (Title[de]=…; "" the untranslated one):
	 * what people read first, on cards and in settings. */
	std::map<std::string, std::string> titles;
	/* The title for a list of languages, most preferred first, as
	 * g_get_language_names() gives them ("de_DE.UTF-8", "de_DE", "de",
	 * "C"…); the untranslated one if none matches; "" if there's none. */
	std::string title_for(const std::vector<std::string> &languages) const;
	bool untrusted = true;
	std::string reach = "local";
	std::vector<std::string> secret;  /* arguments redacted in the audit */
	/* OnceOnly=ARG: a call with this boolean argument true is allowed once
	 * at a time, never by a grant (kill_window's force). */
	std::string once_only;
	/* Replaces=ARG PATH: the string argument ARG is the whole new content
	 * of the user's file PATH ("~/", "$HOME/", "$XDG_CONFIG_HOME/",
	 * "$XDG_DATA_HOME/" or "$XDG_STATE_HOME/" and the rest): its question
	 * shows the change (write_config's rc.xml). Empty: none. */
	std::string replaces_arg, replaces_path;
};

/* Replaces='s path with its folder spelled out from this process's
 * environment (the XDG folders' defaults under $HOME); "" if it can't be. */
std::string replaces_file(const ManifestTool &t);

struct Manifest {
	std::string id, name, error;  /* error: why it can't be used */
	/* How the hub reaches it: "activated" (the hub starts Exec), "registers"
	 * (a running program connects), "compositor" (the compositor's own),
	 * "hosted" (one the compositor hosts, its manifest from ListProviders:
	 * a script's tools). */
	std::string mode = "activated";
	std::string exec;         /* Exec=, quoted as desktop files are */
	std::string script;       /* Script=: a hosted one's file, as the compositor names it */
	/* [Loads]: the code a hosted one's script loaded, each "digest path"
	 * (its paths here), in the order given */
	std::vector<std::string> loads;
	std::string description;  /* the provider's own Description= */
	Localized names, descriptions;  /* Name=, Description= and their translations */
	std::string icon;  /* Icon=: an icon theme's name, or a path (its own claim) */
	std::map<std::string, ManifestTool> tools;
	/* [UI] Kinds=: the Agent UI kinds it renders (ask, choose, form,
	 * output, progress): a UI provider, which registers, offers no tools,
	 * and speaks org.waybox.AgentUI1 on its registration's socket. */
	std::vector<std::string> ui_kinds;
};
Manifest read_manifest(std::string_view ini_text);
/* The kinds a UI provider may render. */
bool ui_kind(std::string_view kind);

/* A tool as the hub offers it. */
struct OfferedTool {
	std::string provider;  /* the manifest's Id */
	std::string provider_name;  /* its Name */
	std::string tool;      /* its own name */
	std::string name;      /* as agents see it */
	ManifestTool manifest;
	json::Object definition;  /* as agents get it */
	bool compositor = false;  /* the compositor's own provider */
};

/* `org.waybar.Waybar` → `waybar`: the last part of an Id, lowercased,
 * other characters as `_`, `__` collapsed, at most 16 characters. */
std::string short_name(const std::string &id);
/* `<short>__<tool>`, lowercase [a-z0-9_-], `__` only as the separator;
 * "" if longer than 48 (refused: the hashed form comes with approval). */
std::string offered_name(const std::string &short_name, const std::string &tool);

/* The live tools, as the manifest and the approval allow them; what's
 * refused or ignored, and why, in `notes`.
 * - `approved`: the tools' definitions as the user approved them (pinned):
 *   what agents get of each (its schemas; the description is the
 *   manifest's). A live tool not among them is refused; a live schema or
 *   description that differs is ignored and logged. nullptr: the
 *   compositor's own, taken as listed (another provider's: none offered).
 * - `compositor`: the compositor's own provider (named in Hello), the only
 *   one that may have its short name; `desktop` and `ui` are the hub's
 *   own. */
/* What agents get of a tool, whole: its name, the manifest's description
 * and title, the schemas of the program's definition (`def`), the hints the
 * manifest implies. merge_tools offers exactly this, and the approval's
 * card shows it. */
json::Object given_definition(const std::string &name, const ManifestTool &t, const json::Value &def);

std::vector<OfferedTool> merge_tools(const Manifest &m, const json::Array &live,
		const json::Array *approved, std::vector<std::string> &notes, bool compositor);
/* Short names no other provider may take. */
bool reserved_short_name(const std::string &short_name, bool compositor);

enum class Level { Off, Ask, Allow };
/* A preset's level for a tool ("safe", "trusted", "full"); an unknown
 * sensitivity is off. */
Level preset_level(const std::string &preset, const OfferedTool &t);

}  // namespace wb::agent

#endif /* WB_AGENT_CATALOG_HPP */
