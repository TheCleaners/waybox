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
 */
#include <optional>
#include <string>

#include "waybox/json.hpp"

namespace wb::agent {

struct Binding {
	std::string id;          /* "b-" and the hash's first 12 hex digits */
	std::string hash;        /* SHA-256 of the token, hex */
	std::string profile;     /* safe, trusted or full */
	std::string label, shown, token_file;
	bool remote = false;
	int64_t created = 0;     /* Unix seconds */
};

/* Reads the bindings (the hub's state); `config_dir` holds tokens/. */
void bindings_load(const std::string &state_dir, const std::string &config_dir);
/* The binding a token belongs to, if any. */
std::optional<Binding> bindings_lookup(const std::string &token);
/* A new binding, its token minted and written: the binding, or why not. */
std::optional<Binding> bindings_create(const std::string &profile, const std::string &label,
		const std::string &shown, bool remote, std::string *error);
/* Removed by its id (its token file too): false if there's none such. */
bool bindings_remove(const std::string &id);
/* For surfaces (AgentHub1's Bindings): no token, ever. */
json::Array bindings_state();
/* A profile a binding may name. */
bool bindings_known_profile(const std::string &profile);

}  // namespace wb::agent

#endif /* WB_AGENT_BINDINGS_HPP */
