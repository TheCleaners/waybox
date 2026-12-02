#ifndef WB_AGENT_UI_TOOLS_HPP
#define WB_AGENT_UI_TOOLS_HPP

/*
 * Agent UI (doc/agent-tools.md, "Agent UI"): the reserved `ui` provider,
 * the hub's own. Its tools let an agent, or a plain script, talk to the
 * user through whatever UI the desktop has: a notice, a question, a
 * choice, a form, streamed output, a file picked.
 *
 * notify goes to freedesktop Notifications directly (never a UI
 * provider's); its buttons wait for the user. The kinds UI providers
 * render (ask, choose, form, output, progress) go to them
 * (ui_providers.hpp), or answer that none renders them; pick_file comes
 * with the portal's file chooser.
 *
 * A request waiting on the user isn't a stuck provider: it reports
 * progress ("waiting for the user's answer") so CallTimeout doesn't end
 * it; CallDeadline still does.
 */
#include <string>
#include <string_view>
#include <vector>

#include "catalog.hpp"
#include "mcp_client.hpp"
#include "tunables.hpp"

namespace wb::agent {

inline constexpr std::string_view kUiProvider = "ui";

void ui_tools_start(const Tunables &t);
void ui_tools_stop();
const std::vector<OfferedTool> &ui_tools();

/* A call: `done` on the main loop. `from`: what the agent calls itself
 * (shown as its claim). A handle for ui_cancel; 0 if it ended at once. */
unsigned ui_call(const OfferedTool &t, const json::Object &args, const std::string &from, unsigned conn,
		McpClient::Done done, McpClient::Progress progress);
/* An agent gone: its outputs closed, its progress ended. */
void ui_agent_left(unsigned conn);
/* Not wanted (the agent cancelled, left, or the stop key): what it shows
 * closes, and it ends as cancelled. */
void ui_cancel(unsigned handle);

/* The notice an agent's notify shows, its text marked as the agent's
 * (pure; unit-tested). */
struct UiNotice {
	std::string summary, body;
	std::vector<std::string> actions;  /* key, label, key, label... */
};
UiNotice ui_notice(const std::string &title, const std::string &body,
		const std::vector<std::string> &labels, const std::string &from);

}  // namespace wb::agent

#endif /* WB_AGENT_UI_TOOLS_HPP */
