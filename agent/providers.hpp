#ifndef WB_AGENT_PROVIDERS_HPP
#define WB_AGENT_PROVIDERS_HPP

/*
 * The hub's providers (doc/agent-tools.md, "Providers"), on its GLib main
 * loop: the compositor's own (its tools on the socket the compositor hands
 * the hub, AGENT_COMPOSITOR_TOOLS_FD, its manifest the one Hello names),
 * other programs' providers (approved by the user): activated, registering,
 * or a sandboxed app's through the Agent portal; and the hub's own
 * (desktop_tools).
 */
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "catalog.hpp"
#include "desktop_tools.hpp"
#include "mcp_client.hpp"
#include "tunables.hpp"

namespace wb::agent {

/* The compositor's provider: its tools on `fd` (taken), its manifest `id`. */
void providers_start_compositor(int fd, const std::string &id, const std::string &hub_version,
		const Tunables &t);
void providers_stop();

/* Other programs' providers (doc/agent-tools.md, "The manifest",
 * "Identity"): the manifests installed in the data folders, each pending
 * until the user approves it (the compositor's confirmation); approved
 * activated ones started (Exec, on a socket pair as their standard input
 * and output), restarted if they end. `state_dir` holds providers.ini. */
void providers_start_external(const std::string &state_dir, const std::string &hub_version,
		const Tunables &t);
/* The registration socket: programs that run anyway (a panel) connect,
 * name their manifest's Id, and are known by their program or the token
 * their approval made (doc/agent-tools.md, "Identity"). */
bool providers_listen(const std::string &path);
/* The providers the compositor hosts (ListProviders: scripts' tools), each
 * Id and manifest text: known as any other program's provider, pending
 * until the user approves that manifest; approved ones opened with `open`
 * (OpenProvider: a socket, or -1 and why). */
void providers_set_hosted(std::vector<std::pair<std::string, std::string>> hosted);
void providers_on_open_hosted(
		std::function<void(const std::string &id, std::function<void(int fd, std::string why)>)> open);
/* The manifests read again (installed, changed, removed): a changed one
 * pending again, its provider stopped. */
void providers_rescan();
/* What the approval shows (its lines: the program, each tool with its
 * sensitivity and description) and the manifest's digest it's for;
 * nothing if there's no such provider (or it can't be used). */
struct ProviderReview {
	std::vector<std::string> lines;
	std::string digest, name;
	std::string definitions;  /* its tools as listed now (their digest), when it's running */
	std::vector<std::string> languages;  /* whose translations it shows: pinned by a yes */
	json::Object details;  /* the same, as fields (providers_details) */
};
std::optional<ProviderReview> providers_review(const std::string &id);
/* Told of a provider whose approval no longer holds (withdrawn, refused,
 * its manifest changed or gone): what was granted for its tools goes. */
void providers_on_approval_lost(std::function<void(const std::string &id)> f);
/* Whether a tool of that name (as agents see it) is one of a provider
 * here, offered now or not. */
bool providers_know_tool(const std::string &name);
/* The user's answer, for the manifest they were shown (its digest): a
 * manifest changed meanwhile isn't approved. */
bool providers_approve(const std::string &id, const std::string &digest,
		const std::string &definitions, const std::vector<std::string> &languages);
/* The languages a provider's texts are shown in to the user (its pinned
 * ones, in the user's order; the compositor's and the hub's own: all of
 * the user's). */
std::vector<std::string> providers_shown_languages(const std::string &id);
/* A provider as the user is shown it (doc/dbus/org.waybox.AgentHub1.xml,
 * ProviderDetails): id, name, icon?, program, description (and
 * description_plain where a translation differs), state, builtin, its
 * tools ({name, title?, sensitivity, reach, description,
 * description_plain?, arguments? once it listed them}), arguments_known.
 * In `languages` (default: the ones it shows); none for an unknown id. */
std::optional<json::Object> providers_details(const std::string &id,
		const std::vector<std::string> *languages = nullptr);
/* Told when a provider's tools wait for the user's review (the hub shows
 * them: their arguments, as assistants will read them): an approved one's,
 * or a sandboxed app's as its session allows (`by_app`: its own doing). */
void providers_on_review(std::function<void(const std::string &id, bool by_app)> f);

/* A sandboxed app's provider (doc/agent-tools.md, "The Agent portal"),
 * its app id verified by the portal. Its manifest is the one its exported
 * desktop file carries, and no other. */
/* Why `app_id` can't offer tools now: no usable manifest of its own, or
 * refused by the user; "" if it can. Reads the manifests again. */
std::string providers_app_refusal(const std::string &app_id);
/* Its connection (`fd`, taken): MCP, the hub its client; nothing offered
 * until the user approved its manifest and its tools as listed. The
 * connection's number, or 0 and why. `may_review(approved)`: whether the
 * user may be shown its tools now without having asked to see them. */
unsigned providers_adopt(int fd, const std::string &app_id, std::function<bool(bool approved)> may_review,
		std::string *why);
bool providers_adopted_open(unsigned number);
/* Closed (its session ended): that connection only, its calls ended. */
void providers_adopted_close(unsigned number, const char *why);
/* Refused (D-Bus may do this, never approve): offered to no agent, at
 * once; `unsaved`: why it couldn't be written (until it is, a restart would
 * read the old approval: tried again every few seconds), else left empty. */
bool providers_refuse(const std::string &id, std::string *unsaved);

/* The hub's own tools (the desktop provider): what the compositor
 * supports, from Hello. */
void providers_start_desktop(bool capture, bool indicator, bool agent_ui, const Tunables &t);

/* What's offered now, every provider's (any level: agents filter by theirs). */
const std::vector<OfferedTool> &offered_tools();
/* The providers, for surfaces (AgentHub1's Providers). */
json::Array providers_state();
/* Told whenever that changes. */
void providers_on_change(std::function<void()> f);

/* Calls an offered tool; `done` on the main loop. A handle for
 * providers_cancel (0: answered already, as failed). */
/* `who`: the indicator's name for the caller (its binding's label); `from`:
 * what it calls itself (Agent UI shows it, as its claim). */
unsigned providers_call(const OfferedTool &t, const json::Object &args, McpClient::Done done,
		McpClient::Progress progress = {}, const std::string &who = {}, bool by_ask = false,
		const std::string &from = {}, unsigned conn = 0);
/* Asks the provider to stop the call: its answer still comes to `done`. */
void providers_cancel(unsigned handle);

}  // namespace wb::agent

#endif /* WB_AGENT_PROVIDERS_HPP */
