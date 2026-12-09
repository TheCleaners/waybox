#ifndef WB_AGENT_TOOLS_PROVIDER_HPP
#define WB_AGENT_TOOLS_PROVIDER_HPP

/*
 * The compositor's own agent tools (doc/agent-tools.md, "A compositor's own
 * tools"): an MCP server on the socket Waybox hands the hub at launch
 * (AGENT_COMPOSITOR_TOOLS_FD), served on the main loop, where the windows
 * are. Its manifest: data/agents/tools/org.waybox.Waybox.ini.
 *
 * So far the read tools: list_windows, window_titles, list_desktops,
 * list_outputs, get_version. The hub decides who may call them.
 */

struct wb_server;
struct AgentToolsProvider;

/* Serves the tools on `fd` (taken). */
AgentToolsProvider *agent_tools_provider_start(struct wb_server *server, int fd);
/* Stops serving and closes the socket. */
void agent_tools_provider_stop(AgentToolsProvider *p);

/* For kill_window's question: what ending the window's program takes with
 * it (its process, its windows by app id), in the compositor's words; ""
 * if the window isn't there or isn't a Wayland window. */
#include <string>
std::string agent_tools_kill_note(struct wb_server *server, const std::string &window);

/* A provider the compositor hosts (a script's tools, script_tool_providers)
 * served on `fd` (taken) until the hub closes it; false if it can't be. */
bool agent_tools_hosted_start(struct wb_server *server, int fd, const std::string &id);
/* Every hosted provider's socket closed (their tools changed, or the hub
 * went): the hub opens the approved ones again. */
void agent_tools_hosted_close_all();

/* The manifest's Id, which the compositor names to the hub in Hello. */
inline constexpr const char *kCompositorProviderId = "org.waybox.Waybox";

#endif /* WB_AGENT_TOOLS_PROVIDER_HPP */
