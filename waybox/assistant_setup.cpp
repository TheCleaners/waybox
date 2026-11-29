#include "waybox/assistant_setup.hpp"

#include <glib.h>

#include "waybox/glib_ptr.hpp"
#include "waybox/jsonc_doc.hpp"

namespace wb::assistant {

std::vector<std::string> shim_words(const std::string &token_file) {
	return {"waybox-mcp", "--token-file", token_file};
}

std::string shim_line(const std::string &token_file) {
	std::string line;
	for (const std::string &w : shim_words(token_file)) {
		if (!line.empty())
			line += ' ';
		line += GCharPtr(g_shell_quote(w.c_str())).get();
	}
	return line;
}

std::optional<std::string> add_server(std::string_view text, std::string_view key,
		const std::vector<std::string> &shim) {
	jsonc::Document doc = jsonc::Document::parse(text);
	if (!doc.ok() || shim.empty())
		return std::nullopt;
	if (auto servers = doc.get({std::string(key)});
			servers && servers->type != jsonc::Value::Type::Object)
		return std::nullopt;  /* (not the servers' object: left alone) */
	/* {"command": "waybox-mcp", "args": ["--token-file", "..."]}, as MCP
	 * clients write a stdio server */
	jsonc::Value server;
	server.type = jsonc::Value::Type::Object;
	jsonc::Value command;
	command.type = jsonc::Value::Type::String;
	command.string = shim.front();
	jsonc::Value args;
	args.type = jsonc::Value::Type::Array;
	for (size_t i = 1; i < shim.size(); ++i) {
		jsonc::Value a;
		a.type = jsonc::Value::Type::String;
		a.string = shim[i];
		args.items.push_back(std::move(a));
	}
	server.members.emplace_back("command", std::move(command));
	server.members.emplace_back("args", std::move(args));
	if (!doc.set({std::string(key), std::string(kServerName)}, server))
		return std::nullopt;
	return doc.text();
}

std::optional<std::string> remove_server(std::string_view text, std::string_view key) {
	jsonc::Document doc = jsonc::Document::parse(text);
	if (!doc.ok())
		return std::nullopt;
	doc.remove({std::string(key), std::string(kServerName)});  /* (not there: as it was) */
	return doc.text();
}

std::string expand_home(std::string_view path, std::string_view home) {
	for (std::string_view prefix : {"~/", "$HOME/"})
		if (path.starts_with(prefix))
			return std::string(home) + "/" + std::string(path.substr(prefix.size()));
	if (path == "~" || path == "$HOME")
		return std::string(home);
	return std::string(path);
}

}  // namespace wb::assistant
