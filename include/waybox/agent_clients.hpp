#pragma once

/* Agent integration files (doc/agent-tools.md, "Agent integrations"): how
 * to add the hub to an agent, turn off its own command tool, and start it
 * with a question. One per agent, named by its app id:
 *
 *   $XDG_DATA_HOME/agents/clients/<app id>.ini            the user's
 *   $XDG_DATA_DIRS/agents/clients/<app id>.ini            the agent's package
 *   <app id>.desktop, group [org.freedesktop.AgentClient1] the agent's, when
 *                                                         Implements= says so
 *   $XDG_DATA_DIRS/agents/clients/fallback/<app id>.ini   a distribution's,
 *                                                         for agents that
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

	std::string app_id;
	Source source = Source::Package;
	std::string path;  /* the file it was read from */
	std::string name;
	std::string icon;     /* an icon name, or an absolute path */
	std::string binary;   /* to tell it's installed */
	std::string mcp_add;  /* a command; %s: the shim's command, as words */
	std::string mcp_remove;
	std::string mcp_config;  /* or a JSON file ("~/..."), and the object of its servers */
	std::string mcp_key;
	std::string shell_off;  /* a command turning off its own command tool */
	std::string ask;        /* a command (%q: the question) or a URL (%u) */
	bool ask_shared = false;
	std::vector<std::string> problems;  /* what was ignored, and why */

	/* A sandboxed app (its description from its desktop file): it connects
	 * through the Agent portal, not the shim. Its McpAdd=, McpRemove=,
	 * McpConfig= and ShellOff= are dropped when read: nothing of a sandboxed
	 * app's is run on the host. */
	bool sandboxed() const { return source == Source::DesktopFile; }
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
 * spliced in), %q by `question` (one word). Nothing if it doesn't parse
 * (an unclosed quote). */
std::optional<std::vector<std::string>> agent_command(std::string_view command,
		const std::vector<std::string> &shim, std::string_view question = {});
/* Ask='s URL with %u: the question, percent-encoded. */
std::string agent_ask_url(std::string_view url, std::string_view question);

}  // namespace wb
