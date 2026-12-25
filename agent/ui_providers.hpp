#ifndef WB_AGENT_UI_PROVIDERS_HPP
#define WB_AGENT_UI_PROVIDERS_HPP

/*
 * UI providers (doc/agent-tools.md, "UI providers"): programs that render
 * Agent UI's kinds (ask, choose, form, output, progress) for the hub. Each
 * registered as any provider does, its manifest saying [UI] Kinds=, and
 * speaks org.waybox.AgentUI1 (doc/dbus/org.waybox.AgentUI1.xml) over that
 * registration's socket as peer-to-peer D-Bus, the hub the client.
 *
 * Routing: a request goes to the first provider for its kind (approved,
 * connected), in Id order until the user picks; one that fails or doesn't
 * answer within UiTimeout gives way to the next. Before falling back the
 * hub closes the request on the first and waits briefly for it to confirm:
 * one that doesn't confirm means no second prompt for a secret or a form
 * (the request fails instead). An answer after a Close is discarded.
 *
 * Its windows: before the first of its requests goes out, the hub tells the
 * compositor its process (UiRequest, open), and waits for it to take it,
 * so any window it opens meanwhile is agent UI; none open any more, it
 * says so. A compositor that doesn't take it: nothing sent to that one.
 *
 * Waybox's own window (waybox-agent-ui) comes last: the hub starts it when
 * a request gets that far, its socket's other end the program's standard
 * input. No registration and no approval: nothing else can be it, so its
 * Id is reserved.
 *
 * Request paths: the hub passes handle_token in the options; the request is
 * /org/waybox/AgentUI1/request/<handle_token> (as portals do), so the hub
 * can close one whose method never answered.
 */
#include <gio/gio.h>

#include <functional>
#include <string>
#include <vector>

#include "waybox/glib_ptr.hpp"
#include "waybox/json.hpp"
#include "mcp_client.hpp"
#include "tunables.hpp"
#include "ui_choice.hpp"

namespace wb::agent {

/* Waybox's own window's Id: never a registered provider's. */
inline constexpr std::string_view kUiBuiltin = "org.waybox.AgentUI";

void ui_providers_start(const Tunables &t);
/* How often a request waiting on the user says so: well within
 * CallTimeout (a third of it, at most every 10 s). */
guint ui_keepalive_ms(const Tunables &t);
/* Who asks, as every surface says it: the name an agent gives itself is a
 * claim, shown escaped and bounded. */
std::string ui_from_text(const std::string &from);

/* The user's choice of what shows each kind ([Agent UI], ui_choice.hpp):
 * set by the settings, followed by every request after. */
void ui_set_choice(UiChoice c);
const UiChoice &ui_choice();
void ui_providers_stop();

/* A registered UI provider on its socket (its registration answered).
 * `usable`: whether the user approved it, asked at each request. */
void ui_providers_attach(const std::string &id, const std::string &name, pid_t pid,
		const std::vector<std::string> &kinds, wb::GObjectPtr<GSocketConnection> sc,
		std::function<bool()> usable);
bool ui_providers_connected(const std::string &id);
/* Its connection closed (refused, the hub's rescan dropped it). */
void ui_providers_drop(const std::string &id);
/* Any usable provider renders `kind`. */
bool ui_providers_render(const std::string &kind);

/* A prompt: Ask, Choose or Form. `args`: the method's arguments before
 * its options (the hub adds options: from, flow, handle_token).
 * `answer`: the agent's result for Response 0's results. `secret`: no
 * second prompt if the first won't close. A handle for ui_prompt_cancel;
 * 0 if it ended at once. */
struct UiPrompt {
	std::string kind, method;
	std::function<std::vector<GVariant *>()> args;  /* (floating, built per try) */
	std::function<void(GVariantBuilder *)> options;  /* its own (default, secret, multiple) */
	std::function<json::Object(GVariant *results)> answer;
	bool secret = false;
	std::string from, flow;
	unsigned conn = 0;
};
unsigned ui_prompt(UiPrompt p, McpClient::Done done, McpClient::Progress progress);
void ui_prompt_cancel(unsigned handle);

/* Outputs and progress: answered at once (within UiTimeout). Ids are the
 * hub's, an agent's own: another's output isn't found. */
void ui_output_open(const std::string &title, const std::string &from, const std::string &flow,
		unsigned conn, McpClient::Done done);
void ui_output_append(const std::string &id, const std::string &text, unsigned conn, McpClient::Done done);
void ui_output_close(const std::string &id, unsigned conn, McpClient::Done done);
void ui_progress(const std::string &id, double fraction, const std::string &text, unsigned conn,
		McpClient::Done done);

/* A pick's card (ui__pick_file), in Waybox's own window only, never a
 * provider's: the pick is the user's consent to share a file. Its window
 * held as agent UI first (UiRequest); `shown` once it's up, with the
 * portal's parent_window for it ("wayland:HANDLE", xdg-foreign: the
 * chooser attached to it is agent UI too), or "" and why it isn't. The
 * user closing it: `closed`. A handle for ui_pick_card_close; 0 if it
 * ended at once. */
unsigned ui_pick_card(const std::string &prompt, bool save, const std::string &from,
		std::function<void(std::string parent_window, std::string why)> shown, std::function<void()> closed);
void ui_pick_card_close(unsigned handle);

/* An agent gone: its outputs closed, its progress ended. */
void ui_providers_agent_left(unsigned conn);

}  // namespace wb::agent

#endif /* WB_AGENT_UI_PROVIDERS_HPP */
