#pragma once

/* Agent integration files (doc/agent-tools.md, "Agent integrations"): how
 * to add the hub to an agent, turn off its own command tool, and start it
 * with a question. One per agent, named by its app id:
 *
 *   $XDG_DATA_HOME/agents/clients/<app id>.ini            the user's
 *   $XDG_DATA_DIRS/agents/clients/<app id>.ini            the agent's package
 *   <app id>.desktop, group [org.freedesktop.AgentClient1] the agent's, when
 *                                                         Implements= says so
 *   <data folder>/agents/clients/fallback/<app id>.ini    a distribution's
 *                                                         (or one installed
 *                                                         for the user: any
 *                                                         data folder), for
 *                                                         agents that
 *                                                         describe themselves
 *                                                         nowhere
 *
 * For an app id, the first of those that has it is the one used: the
 * agent's own description is the authority over a fallback's. */

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb {

struct AgentClient {
	enum class Source { User, Package, DesktopFile, Fallback };
	/* What its desktop file says it runs in (X-Flatpak=, X-SnapInstanceName=). */
	enum class Sandbox { None, Flatpak, Snap };

	std::string app_id;
	Source source = Source::Package;
	std::string path;  /* the file it was read from */
	Sandbox sandbox = Sandbox::None;
	std::string sandbox_id;  /* its Flatpak app id, or its Snap instance */
	std::string name;
	std::string icon;     /* an icon name, or an absolute path */
	std::string binary;   /* to tell it's installed */
	std::string mcp_add;  /* a command; %s: the shim's command, as words */
	std::string mcp_remove;
	std::string mcp_config;  /* or a JSON file ("~/..."), and the object of its servers */
	std::string mcp_key;
	/* The server's entry as its configuration holds it (JSON, "%command",
	 * "%args", "%argv" filled: assistant::server_entry): McpConfig='s
	 * entry, McpAdd='s %j. Empty: {"command": …, "args": […]}. */
	std::string mcp_entry;
	std::string shell_off;  /* a command turning off its own command tool */
	std::string ask;        /* a command (%q: the question) or a URL (%u) */
	bool ask_shared = false;
	/* How an ACP frontend starts it (a command, as ShellOff=; it speaks the
	 * Agent Client Protocol on its stdin and stdout). Kept for frontends to
	 * find; Waybox runs nothing with it (doc/agent-tools.md, "Agents with a
	 * frontend of their own (ACP)"). */
	std::string acp;
	std::vector<std::string> problems;  /* what was ignored, and why */

	/* A sandboxed app (Flatpak, Snap: its desktop file says): it connects
	 * through the Agent portal, not the shim, so its McpAdd=, McpRemove=
	 * and McpConfig= are dropped when read; its ShellOff= and a command
	 * Ask= run only in its sandbox (agent_command_for), a Snap's not at
	 * all (dropped too). A host app's desktop file is read as an .ini. */
	bool sandboxed() const { return sandbox != Sandbox::None; }
	/* Ask= is a URL (a scheme, "://"), not a command. */
	bool ask_is_url() const;
};

/* One description, from an .ini's text ([Agent]) or a desktop file's
 * ([org.freedesktop.AgentClient1], only when its Implements= lists it).
 * Nothing if it's neither, or its Version= isn't 1. */
std::optional<AgentClient> parse_agent_client(std::string_view app_id, std::string_view text,
		AgentClient::Source source);

/* Every agent described, one per app id, as the precedence above says.
 * `data_home` is $XDG_DATA_HOME, `data_dirs` $XDG_DATA_DIRS's folders. */
std::vector<AgentClient> load_agent_clients(const std::string &data_home,
		const std::vector<std::string> &data_dirs);
/* The same with the process's own XDG folders. */
std::vector<AgentClient> load_agent_clients();

/* A command's words with its placeholders filled: %s by `shim` (its words,
 * spliced in), %q by `question`, %j by `entry` (the server's entry as one
 * line of JSON). Nothing if it doesn't parse (an unclosed quote). */
std::optional<std::vector<std::string>> agent_command(std::string_view command,
		const std::vector<std::string> &shim, std::string_view question = {},
		std::string_view entry = {});
/* The same, run as the agent runs: a sandboxed app's in its sandbox
 * (flatpak run --command=PROGRAM APPID ARGS...), never on the host;
 * nothing for a Snap (no way to run a given command in it) or if it
 * doesn't parse. */
std::optional<std::vector<std::string>> agent_command_for(const AgentClient &c,
		std::string_view command, const std::vector<std::string> &shim,
		std::string_view question = {});
/* Ask='s URL with %u: the question, percent-encoded. */
std::string agent_ask_url(std::string_view url, std::string_view question);

}  // namespace wb
