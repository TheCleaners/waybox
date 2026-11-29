#pragma once

/* Writing an agent's configuration once it's bound (wbconf's "Add
 * assistant"): the hub's server added to the agent by its integration
 * file's McpAdd= command or its McpConfig= JSON file. */

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb::assistant {

/* The name the hub's server takes in an agent's configuration. */
inline constexpr std::string_view kServerName = "desktop";

/* The shim's command for a binding: what an agent runs to reach the hub. */
std::vector<std::string> shim_words(const std::string &token_file);
/* The same as one line, quoted as a shell would need (for an agent nothing
 * describes: shown to the user, to add by hand). */
std::string shim_line(const std::string &token_file);

/* An agent's JSON (or JSONC) configuration with the hub's server set
 * under `key` (an object of servers; made if missing), in place: the rest
 * of the text as it was. Nothing if the text isn't JSON, or `key` holds
 * something other than an object. */
std::optional<std::string> add_server(std::string_view text, std::string_view key,
		const std::vector<std::string> &shim);
/* The same with the hub's server taken out (the text as it was if it
 * wasn't there). */
std::optional<std::string> remove_server(std::string_view text, std::string_view key);

/* "~/x" and "$HOME/x" with the home folder spelled out. */
std::string expand_home(std::string_view path, std::string_view home);

}  // namespace wb::assistant
