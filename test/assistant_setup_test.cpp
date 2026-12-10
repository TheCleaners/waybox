#include "wb_test.hpp"

#include "waybox/assistant_setup.hpp"

#include <string>

namespace as = wb::assistant;

WB_TEST(assistant_shim_command) {
	WB_CHECK((as::shim_words("/t/tok") == std::vector<std::string>{"waybox-mcp", "--token-file", "/t/tok"}));
	WB_CHECK(as::shim_line("/home/me/my tokens/a") == "'waybox-mcp' '--token-file' '/home/me/my tokens/a'");
}

WB_TEST(assistant_json_config_edited_in_place) {
	auto shim = as::shim_words("/t/tok");
	/* The rest kept as it was (a comment, another server, its layout). */
	const std::string before = "{\n  // mine\n  \"theme\": \"dark\",\n  \"mcpServers\": {\n"
			"    \"files\": {\"command\": \"fs-mcp\"}\n  }\n}\n";
	auto after = as::add_server(before, "mcpServers", shim);
	WB_CHECK(after.has_value());
	if (after) {
		WB_CHECK(after->find("// mine") != std::string::npos);
		WB_CHECK(after->find("\"files\": {\"command\": \"fs-mcp\"}") != std::string::npos);
		WB_CHECK(after->find("\"desktop\"") != std::string::npos);
		WB_CHECK(after->find("\"--token-file\"") != std::string::npos &&
				after->find("\"/t/tok\"") != std::string::npos);
		/* Again: replaced, not doubled; then taken out, the rest as it was. */
		auto again = as::add_server(*after, "mcpServers", shim);
		WB_CHECK(again && *again == *after);
		auto removed = as::remove_server(*after, "mcpServers");
		WB_CHECK(removed && removed->find("\"desktop\"") == std::string::npos &&
				removed->find("\"files\"") != std::string::npos);
	}
	/* An empty file, and one without the key: made. */
	auto fresh = as::add_server("", "mcpServers", shim);
	WB_CHECK(fresh && fresh->find("\"mcpServers\"") != std::string::npos);
	WB_CHECK(as::add_server("{\"x\": 1}", "servers", shim).has_value());
	/* Not JSON, or the key not an object: left alone. */
	WB_CHECK(!as::add_server("{broken", "mcpServers", shim));
	WB_CHECK(!as::add_server("{\"mcpServers\": [1]}", "mcpServers", shim));
}

WB_TEST(assistant_server_entry_shapes) {
	auto shim = as::shim_words("/t/tok");
	/* The usual entry, and as one line (a command's %j). */
	WB_CHECK(as::server_entry_line("", shim) ==
			R"({"command": "waybox-mcp","args": ["--token-file", "/t/tok"]})");
	/* An agent's own shape: its other members as written, in its order;
	 * only strings that are exactly a placeholder filled. */
	auto local = as::server_entry_line(R"({"type": "local", "command": "%argv", "note": "%args!"})", shim);
	WB_CHECK(local == R"({"type": "local","command": ["waybox-mcp", "--token-file", "/t/tok"],"note": "%args!"})");
	auto nested = as::server_entry_line(R"({"type": "stdio", "run": {"cmd": "%command", "with": "%args"}})", shim);
	WB_CHECK(nested ==
			R"({"type": "stdio","run": {"cmd": "waybox-mcp","with": ["--token-file", "/t/tok"]}})");
	/* Not an object: nothing (and nothing added with it). */
	WB_CHECK(!as::server_entry("[\"%argv\"]", shim));
	WB_CHECK(!as::server_entry("{broken", shim));
	WB_CHECK(!as::server_entry("", {}));
	WB_CHECK(!as::add_server("{}", "mcp", shim, "\"%argv\""));
	/* Written in place under its key, in that shape. */
	auto after = as::add_server("{\n  // mine\n  \"mcp\": {}\n}\n", "mcp", shim,
			R"({"type": "local", "command": "%argv"})");
	WB_CHECK(after && after->find("// mine") != std::string::npos &&
			after->find("\"type\": \"local\"") != std::string::npos &&
			after->find("\"args\"") == std::string::npos);
}

WB_TEST(assistant_home_spelled_out) {
	WB_CHECK(as::expand_home("~/.pi/agent/mcp.json", "/home/me") == "/home/me/.pi/agent/mcp.json");
	WB_CHECK(as::expand_home("$HOME/x", "/home/me") == "/home/me/x");
	WB_CHECK(as::expand_home("/etc/x", "/home/me") == "/etc/x");
}
