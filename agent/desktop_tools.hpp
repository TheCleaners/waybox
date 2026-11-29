#ifndef WB_AGENT_DESKTOP_TOOLS_HPP
#define WB_AGENT_DESKTOP_TOOLS_HPP

/*
 * The hub's own tools (doc/agent-tools.md, "The hub's own tools: capture
 * and input"): the reserved `desktop` provider, built on the compositor
 * interface. So far desktop__capture_window, offered when the compositor
 * says it has capture and the indicator (Hello).
 */
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "catalog.hpp"
#include "mcp_client.hpp"
#include "tunables.hpp"

namespace wb::agent {

inline constexpr std::string_view kDesktopProvider = "desktop";

/* What the compositor said it supports, and the limits to hold to. */
void desktop_tools_start(bool capture, bool indicator, const Tunables &t);
void desktop_tools_stop();
const std::vector<OfferedTool> &desktop_tools();

/* A call: `done` on the main loop. `who`: the caller's label (the
 * indicator's). A handle for desktop_cancel. */
unsigned desktop_call(const OfferedTool &t, const json::Object &args, const std::string &who,
		bool by_ask, McpClient::Done done);
/* Not wanted: ends it now, as a provider's cancelled call would. */
void desktop_cancel(unsigned handle);

/* An image as MCP content (pure; unit-tested): the PNG's size from its
 * header, and the image in base64. Nothing, and why, if it isn't a PNG. */
std::optional<json::Object> png_result(std::string_view png, std::string_view window,
		std::string *why);

}  // namespace wb::agent

#endif /* WB_AGENT_DESKTOP_TOOLS_HPP */
