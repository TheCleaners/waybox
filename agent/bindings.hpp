#ifndef WB_AGENT_BINDINGS_HPP
#define WB_AGENT_BINDINGS_HPP

/*
 * Agents bound to profiles (doc/agent-tools.md, "Agent profiles"): each
 * binding a token, minted once the user confirms it on the compositor's
 * card, written to a file of its own (mode 0600, under
 * $XDG_CONFIG_HOME/agents/tools/tokens/) for the agent's configuration to
 * name (waybox-mcp --token-file PATH). The hub keeps only the token's
 * SHA-256, with the profile and label, in its state
 * ($XDG_STATE_HOME/agents/tools/bindings.ini): never in the user's
 * settings, which the hub never writes.
 *
 * A token is 256 bits from the system's random source, base64url; it's
 * compared by its hash, in constant time. A binding removed: its token
 * works no more.
 *
 * A sandboxed app's remembered answer (the Agent portal) is a binding too,
 * bound to its app id (verified by the portal: no token file to copy) and
 * role, [Binding app:APP_ID] in the state. Its restore token, returned to
 * the app, is kept the same way (its hash only), and is good for one
 * Start: each one redeemed is replaced by a new one.
 */
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "waybox/json.hpp"

namespace wb::agent {

struct Binding {
	std::string id;          /* "b-" and the hash's first 12 hex digits */
	std::string hash;        /* SHA-256 of the token, hex */
	std::string profile;     /* safe, trusted or full */
	std::string label, shown, token_file;
	/* The agent integration it was set up for (an app id, as the settings
	 * said: unverified, a pointer to its description, never an identity). */
	std::string integration;
	bool remote = false;
	int64_t created = 0;     /* Unix seconds */
	/* A sandboxed app's (the Agent portal): its app id and role ("agent"),
	 * and its restore token's SHA-256; no token, no file. */
	std::string app_id, role, restore_hash;
};

/* Reads the bindings (the hub's state); `config_dir` holds tokens/. */
void bindings_load(const std::string &state_dir, const std::string &config_dir);
/* The binding a token belongs to, if any. */
std::optional<Binding> bindings_lookup(const std::string &token);
/* A new binding, its token minted and written: the binding, or why not. */
std::optional<Binding> bindings_create(const std::string &profile, const std::string &label,
		const std::string &shown, const std::string &integration, bool remote, std::string *error);
/* A binding labeled so already (labels name bindings: one each; "" names
 * none). */
bool bindings_label_taken(std::string_view label);
/* An app id as an integration may name one (reverse-DNS, as desktop
 * files are named). */
bool bindings_valid_integration(std::string_view app_id);
/* Removed by its id (its token file too): false if there's none such. Its
 * token works no more at once; `unsaved`: why the state couldn't be written
 * (until it is, a restart would read the old: tried again every few
 * seconds), else left empty. */
bool bindings_remove(const std::string &id, std::string *unsaved);
/* A removal not written yet. */
bool bindings_unsaved();
/* For surfaces (AgentHub1's Bindings): no token, ever. */
json::Array bindings_state();
/* An app id as the Agent portal gives one: a Flatpak's (as
 * bindings_valid_integration) or a Snap's ("snap.INSTANCE"). */
bool bindings_valid_app(std::string_view app_id);
/* A sandboxed app's remembered answer for `role`, if it has one. */
std::optional<Binding> bindings_app(const std::string &app_id, const std::string &role);
/* Remembered (a binding made, or its profile kept and its restore token
 * replaced): the binding and its new restore token, or none and why. */
std::optional<std::pair<Binding, std::string>> bindings_app_remember(const std::string &app_id,
		const std::string &role, const std::string &profile, std::string *error);
/* A restore token presented by `app_id` for `role`: redeemed (its binding,
 * and the token that replaces it in `next`: "" if the new one couldn't be
 * written, the old one kept), one no binding has (revoked, used, made up),
 * or another app's or role's (refused: logged by the caller). */
enum class Restore { Redeemed, Unknown, OtherApp };
Restore bindings_app_redeem(const std::string &app_id, const std::string &role, const std::string &token,
		Binding *b, std::string *next);
/* A profile a binding may name. */
bool bindings_known_profile(const std::string &profile);

}  // namespace wb::agent

#endif /* WB_AGENT_BINDINGS_HPP */
