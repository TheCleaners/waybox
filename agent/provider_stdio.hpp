#ifndef WB_AGENT_PROVIDER_STDIO_HPP
#define WB_AGENT_PROVIDER_STDIO_HPP

/*
 * A provider program's side of its connection to the hub, as an activated
 * provider gets it (doc/agent-tools.md, "Transport"): MCP on stdin and
 * stdout, a line each, with the hub as the client. The hub's own McpServer
 * (either era) answers, its tools from a ToolSource. For the providers
 * Waybox ships for a class of programs (waybox-media-tools first).
 */
#include <string>
#include <vector>

#include "mcp_agent.hpp"

namespace wb::agent {

class StdioProvider {
public:
	StdioProvider(std::string name, std::string version, ToolSource &tools);
	/* Serves until the hub closes the connection: 0, or 1 on a read error. */
	int run();
	/* What a ToolSource answered later (an asynchronous call's complete()
	 * or fail()), sent now. */
	void flush();
	McpServer &server() { return server_; }
	/* Lines to the hub, each with its newline. */
	void send(const std::vector<std::string> &lines);

private:
	McpServer server_;
};

}  // namespace wb::agent

#endif /* WB_AGENT_PROVIDER_STDIO_HPP */
