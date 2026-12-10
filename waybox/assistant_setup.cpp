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

namespace {

jsonc::Value string_value(const std::string &s) {
	jsonc::Value v;
	v.type = jsonc::Value::Type::String;
	v.string = s;
	return v;
}

jsonc::Value array_value(std::vector<std::string>::const_iterator from,
		std::vector<std::string>::const_iterator to) {
	jsonc::Value v;
	v.type = jsonc::Value::Type::Array;
	for (auto it = from; it != to; ++it)
		v.items.push_back(string_value(*it));
	return v;
}

void fill(jsonc::Value &v, const std::vector<std::string> &shim) {
	using Type = jsonc::Value::Type;
	if (v.type == Type::String) {
		if (v.string == "%command")
			v = string_value(shim.front());
		else if (v.string == "%args")
			v = array_value(std::next(shim.begin()), shim.end());
		else if (v.string == "%argv")
			v = array_value(shim.begin(), shim.end());
	}
	for (jsonc::Value &item : v.items)
		fill(item, shim);
	for (jsonc::Value::Member &m : v.members)
		fill(m.second, shim);
}

/* One line: what serialize() puts on lines, joined (its strings never hold
 * a raw newline: escaped). */
std::string one_line(const jsonc::Value &v) {
	std::string text = jsonc::serialize(v, "", "");
	std::string out;
	for (char c : text)
		if (c != '\n')
			out += c;
	return out;
}

}  // namespace

std::optional<jsonc::Value> server_entry(std::string_view entry, const std::vector<std::string> &shim) {
	if (shim.empty())
		return std::nullopt;
	jsonc::Document doc = jsonc::Document::parse(entry.empty() ? kDefaultEntry : entry);
	std::optional<jsonc::Value> v = doc.ok() ? doc.get({}) : std::nullopt;
	if (!v || v->type != jsonc::Value::Type::Object)
		return std::nullopt;
	fill(*v, shim);
	return v;
}

std::optional<std::string> server_entry_line(std::string_view entry,
		const std::vector<std::string> &shim) {
	auto v = server_entry(entry, shim);
	if (!v)
		return std::nullopt;
	return one_line(*v);
}

std::optional<std::string> add_server(std::string_view text, std::string_view key,
		const std::vector<std::string> &shim, std::string_view entry) {
	jsonc::Document doc = jsonc::Document::parse(text);
	if (!doc.ok())
		return std::nullopt;
	if (auto servers = doc.get({std::string(key)});
			servers && servers->type != jsonc::Value::Type::Object)
		return std::nullopt;  /* (not the servers' object: left alone) */
	auto server = server_entry(entry, shim);
	if (!server || !doc.set({std::string(key), std::string(kServerName)}, *server))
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
