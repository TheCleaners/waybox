#include "waybox/agent_clients.hpp"

#include <glib.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <ranges>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "waybox/glib_ptr.hpp"
#include "waybox/ini_doc.hpp"
#include "waybox/json.hpp"
#include "waybox/parse.hpp"
#include "waybox/contains.hpp"

namespace fs = std::filesystem;

namespace wb {

namespace {

constexpr std::string_view kInterface = "org.freedesktop.AgentClient1";

const std::unordered_set<std::string_view> kKeys = {"Version", "Name", "Icon", "Binary",
		"McpAdd", "McpRemove", "McpConfig", "McpKey", "McpEntry", "ShellOff", "Ask", "AskShared", "Acp"};

std::string read_file(const fs::path &p) {
	std::ifstream in(p, std::ios::binary);
	std::ostringstream s;
	s << in.rdbuf();
	return s.str();
}

/* A string value exactly `word`, anywhere in `v`. */
bool holds(const json::Value &v, std::string_view word) {
	if (const std::string *s = v.string())
		return *s == word;
	if (const json::Array *a = v.array())
		return std::ranges::any_of(*a, [word](const json::Value &i) { return holds(i, word); });
	if (const json::Object *o = v.object())
		return std::ranges::any_of(*o, [word](const auto &m) { return holds(m.second, word); });
	return false;
}

/* "a;b;c;" -> a, b, c */
bool lists(std::string_view list, std::string_view item) {
	return std::ranges::any_of(list | std::views::split(';'), [item](auto part) {
		return std::string_view(part.begin(), part.end()) == item;
	});
}

}  // namespace

bool AgentClient::ask_is_url() const {
	size_t colon = ask.find("://");
	return colon != std::string::npos && colon > 0 &&
			std::ranges::all_of(std::string_view(ask).substr(0, colon), [](char c) {
				return g_ascii_isalnum(c) || c == '+' || c == '-' || c == '.';
			});
}

std::optional<AgentClient> parse_agent_client(std::string_view app_id, std::string_view text,
		AgentClient::Source source) {
	ini::Document doc = ini::Document::parse(text);
	const bool desktop = source == AgentClient::Source::DesktopFile;
	if (desktop && !lists(doc.get("Desktop Entry", "Implements").value_or(""), kInterface))
		return std::nullopt;
	const std::string section = desktop ? std::string(kInterface) : "Agent";
	auto sections = doc.sections();
	if (std::ranges::find(sections, section) == sections.end())
		return std::nullopt;
	if (auto v = doc.get(section, "Version"); v && *v != "1")
		return std::nullopt;  /* (a later version: not this reader's) */

	AgentClient c;
	c.app_id = std::string(app_id);
	c.source = source;
	auto get = [&](std::string_view key) { return doc.get(section, key).value_or(""); };
	c.name = get("Name");
	c.icon = get("Icon");
	if (desktop) {
		/* Sandboxed is what the desktop file says (Flatpak exports its
		 * X-Flatpak=, Snap its X-SnapInstanceName=). */
		if (auto id = doc.get("Desktop Entry", "X-Flatpak"); id && !id->empty()) {
			c.sandbox = AgentClient::Sandbox::Flatpak;
			c.sandbox_id = *id;
		} else if (auto snap = doc.get("Desktop Entry", "X-SnapInstanceName"); snap && !snap->empty()) {
			c.sandbox = AgentClient::Sandbox::Snap;
			c.sandbox_id = *snap;
		}
	}
	if (desktop) {  /* (the entry's own, unless the group says otherwise) */
		if (c.name.empty())
			c.name = doc.get("Desktop Entry", "Name").value_or("");
		if (c.icon.empty())
			c.icon = doc.get("Desktop Entry", "Icon").value_or("");
	}
	if (c.name.empty())
		c.name = c.app_id;
	c.binary = get("Binary");
	if (desktop && c.binary.empty())  /* (a host app's: its entry's TryExec=) */
		c.binary = doc.get("Desktop Entry", "TryExec").value_or("");
	c.mcp_add = get("McpAdd");
	c.mcp_remove = get("McpRemove");
	c.mcp_config = get("McpConfig");
	c.mcp_key = get("McpKey");
	c.mcp_entry = get("McpEntry");
	c.shell_off = get("ShellOff");
	c.ask = get("Ask");
	c.acp = get("Acp");
	if (auto shared = doc.get(section, "AskShared")) {
		if (auto b = parse<bool>(*shared))
			c.ask_shared = *b;
		else
			c.problems.push_back("AskShared=" + *shared + ": true or false; false is used");
	}
	for (const auto &[key, value] : doc.entries(section))
		if (!kKeys.contains(key))
			c.problems.push_back(key + "=: not a key of " + section + "; ignored");
	if (c.sandboxed()) {
		/* It connects through the Agent portal: no server to add. */
		for (auto [key, field] : {std::pair{"McpAdd", &c.mcp_add}, {"McpRemove", &c.mcp_remove},
				{"McpConfig", &c.mcp_config}})
			if (!field->empty()) {
				c.problems.push_back(std::string(key) +
						"=: a sandboxed app connects through the Agent portal; ignored");
				field->clear();
			}
		c.mcp_key.clear();
		if (!c.mcp_entry.empty())
			c.problems.push_back("McpEntry=: a sandboxed app connects through the Agent portal; ignored");
		c.mcp_entry.clear();
		/* A Snap's commands can't be run in its sandbox, and never on the
		 * host: dropped (a URL Ask= is kept). */
		if (c.sandbox == AgentClient::Sandbox::Snap) {
			if (!c.shell_off.empty())
				c.problems.push_back("ShellOff=: a Snap's command can't be run in its sandbox; ignored");
			c.shell_off.clear();
			if (!c.acp.empty())
				c.problems.push_back("Acp=: a Snap's command can't be run in its sandbox; ignored");
			c.acp.clear();
			if (!c.ask.empty() && !c.ask_is_url()) {
				c.problems.push_back("Ask=: a Snap's command can't be run in its sandbox; ignored");
				c.ask.clear();
			}
		}
	}
	if (!c.mcp_add.empty() && !c.mcp_config.empty())
		c.problems.push_back("McpAdd= and McpConfig= both: the command is used");
	if (!c.mcp_config.empty() && c.mcp_key.empty()) {
		c.mcp_key = "mcpServers";
		c.problems.push_back("McpConfig= without McpKey=: mcpServers is used");
	}
	if (!c.mcp_entry.empty()) {
		auto entry = json::parse(c.mcp_entry);
		const char *bad = !entry || entry->object() == nullptr ? "not a JSON object"
				: !holds(*entry, "%command") && !holds(*entry, "%argv") ? "no \"%command\" or \"%argv\""
				: nullptr;
		if (bad != nullptr) {
			c.problems.push_back(std::string("McpEntry=: ") + bad + "; the usual entry is used");
			c.mcp_entry.clear();
		}
	}
	if (!c.mcp_add.empty() && !wb::contains(c.mcp_add, "%s") && !wb::contains(c.mcp_add, "%j"))
		c.problems.push_back("McpAdd=: no %s or %j, where the hub's command goes");
	if (!c.ask.empty() && !c.ask_is_url() && !wb::contains(c.ask, "%q"))
		c.problems.push_back("Ask=: no %q, where the question goes");
	return c;
}

std::vector<AgentClient> load_agent_clients(const std::string &data_home,
		const std::vector<std::string> &data_dirs) {
	using Source = AgentClient::Source;
	std::unordered_map<std::string, AgentClient> best;
	auto rank = [](Source s) { return static_cast<int>(s); };  /* (the order is the precedence) */
	auto offer = [&](const fs::path &file, std::string_view id, Source source) {
		std::error_code ec;
		if (!fs::is_regular_file(file, ec))
			return;
		if (auto it = best.find(std::string(id)); it != best.end() && rank(it->second.source) <= rank(source))
			return;  /* (one ranked as high or higher is there already) */
		if (auto c = parse_agent_client(id, read_file(file), source)) {
			c->path = file.string();
			best.insert_or_assign(std::string(id), std::move(*c));
		}
	};
	auto each_file = [](const fs::path &dir, std::string_view ext, auto &&fn) {
		std::error_code ec;
		for (const fs::directory_entry &e : fs::directory_iterator(dir, ec))
			if (e.path().extension() == ext)
				fn(e.path(), e.path().stem().string());
	};
	/* (each folder in order, the first of each kind winning: a later one
	 * of the same rank is skipped by offer) */
	if (!data_home.empty()) {
		each_file(fs::path(data_home) / "agents" / "clients", ".ini",
				[&](const fs::path &f, const std::string &id) { offer(f, id, Source::User); });
	}
	for (const std::string &dir : data_dirs)
		each_file(fs::path(dir) / "agents" / "clients", ".ini",
				[&](const fs::path &f, const std::string &id) { offer(f, id, Source::Package); });
	std::vector<std::string> app_dirs;
	if (!data_home.empty())
		app_dirs.push_back(data_home);
	app_dirs.insert(app_dirs.end(), data_dirs.begin(), data_dirs.end());
	for (const std::string &dir : app_dirs)
		each_file(fs::path(dir) / "applications", ".desktop",
				[&](const fs::path &f, const std::string &id) { offer(f, id, Source::DesktopFile); });
	for (const std::string &dir : app_dirs)  /* (the data folders, as for desktop files) */
		each_file(fs::path(dir) / "agents" / "clients" / "fallback", ".ini",
				[&](const fs::path &f, const std::string &id) { offer(f, id, Source::Fallback); });

	std::vector<AgentClient> out;
	for (auto &[id, c] : best)
		out.push_back(std::move(c));
	std::ranges::sort(out, {}, &AgentClient::name);  /* (as the settings list them) */
	return out;
}

std::vector<AgentClient> load_agent_clients() {
	std::vector<std::string> dirs;
	for (const char *const *d = g_get_system_data_dirs(); *d != nullptr; ++d)
		dirs.emplace_back(*d);
	return load_agent_clients(g_get_user_data_dir(), dirs);
}

std::optional<std::vector<std::string>> agent_command(std::string_view command,
		const std::vector<std::string> &shim, std::string_view question, std::string_view entry) {
	GStrvPtr argv;
	if (!g_shell_parse_argv(std::string(command).c_str(), nullptr, out_ptr(argv), nullptr))
		return std::nullopt;
	std::vector<std::string> out;
	for (char **w = argv.get(); *w != nullptr; ++w) {
		std::string_view word = *w;
		if (word == "%s") {
			out.insert(out.end(), shim.begin(), shim.end());
			continue;
		}
		std::string filled;
		for (size_t i = 0; i < word.size(); ++i) {
			if (word[i] == '%' && i + 1 < word.size()) {
				char c = word[i + 1];
				if (c == 'q') { filled += question; ++i; continue; }
				if (c == 'j') { filled += entry; ++i; continue; }
				if (c == '%') { filled += '%'; ++i; continue; }
			}
			filled += word[i];
		}
		out.push_back(std::move(filled));
	}
	return out;
}

std::optional<std::vector<std::string>> agent_command_for(const AgentClient &c,
		std::string_view command, const std::vector<std::string> &shim, std::string_view question) {
	auto words = agent_command(command, shim, question);
	if (!words || words->empty() || c.sandbox == AgentClient::Sandbox::None)
		return words;
	if (c.sandbox != AgentClient::Sandbox::Flatpak)
		return std::nullopt;
	std::vector<std::string> out = {"flatpak", "run", "--command=" + words->front(), c.sandbox_id};
	out.insert(out.end(), std::next(words->begin()), words->end());
	return out;
}

std::string agent_ask_url(std::string_view url, std::string_view question) {
	std::string encoded;
	for (unsigned char c : question) {
		if (g_ascii_isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~')
			encoded += static_cast<char>(c);
		else
			encoded += std::format("%{:02X}", static_cast<unsigned>(c));
	}
	std::string out;
	for (size_t i = 0; i < url.size(); ++i) {
		if (url[i] == '%' && i + 1 < url.size() && url[i + 1] == 'u') {
			out += encoded;
			++i;
		} else {
			out += url[i];
		}
	}
	return out;
}

}  // namespace wb
