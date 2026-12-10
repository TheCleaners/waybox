#pragma once

/* Writing an agent's configuration once it's bound (wbconf's "Add
 * assistant"): the hub's server added to the agent by its integration
 * file's McpAdd= command or its McpConfig= JSON file. */

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "waybox/jsonc_doc.hpp"

namespace wb::assistant {

/* The name the hub's server takes in an agent's configuration. */
inline constexpr std::string_view kServerName = "desktop";

/* The shim's command for a binding: what an agent runs to reach the hub. */
std::vector<std::string> shim_words(const std::string &token_file);
/* The same as one line, quoted as a shell would need (for an agent nothing
 * describes: shown to the user, to add by hand). */
std::string shim_line(const std::string &token_file);

/* The server's entry as an MCP client usually writes a stdio server. */
inline constexpr std::string_view kDefaultEntry = R"({"command": "%command", "args": "%args"})";

/* The hub's server as the agent's configuration holds it: its integration
 * file's McpEntry= (a JSON object; kDefaultEntry if empty) with each string
 * that's exactly "%command" made the shim's program, "%args" its arguments
 * (an array), "%argv" both (an array). Nothing if it isn't a JSON object,
 * or the shim is empty. */
std::optional<jsonc::Value> server_entry(std::string_view entry, const std::vector<std::string> &shim);
/* The same as one line of JSON (a command's %j). */
std::optional<std::string> server_entry_line(std::string_view entry,
		const std::vector<std::string> &shim);

/* An agent's JSON (or JSONC) configuration with the hub's server set
 * under `key` (an object of servers; made if missing), in place: the rest
 * of the text as it was. `entry` as server_entry's. Nothing if the text
 * isn't JSON, `key` holds something other than an object, or the entry
 * isn't a JSON object. */
std::optional<std::string> add_server(std::string_view text, std::string_view key,
		const std::vector<std::string> &shim, std::string_view entry = {});
/* The same with the hub's server taken out (the text as it was if it
 * wasn't there). */
std::optional<std::string> remove_server(std::string_view text, std::string_view key);

/* "~/x" and "$HOME/x" with the home folder spelled out. */
std::string expand_home(std::string_view path, std::string_view home);

}  // namespace wb::assistant
