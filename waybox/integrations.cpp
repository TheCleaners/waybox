/*
 * Integrations (see integrations.hpp).
 */
#include "waybox/numbers.hpp"
#include "waybox/integrations.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_set>
#include <utility>
#include "waybox/find_ptr.hpp"

#include "waybox/startup.hpp"
#include "waybox/contains.hpp"

namespace fs = std::filesystem;

namespace wb {

namespace {

std::string_view trim(std::string_view s) {
	size_t b = s.find_first_not_of(" \t\r");
	if (b == std::string_view::npos)
		return {};
	return s.substr(b, s.find_last_not_of(" \t\r") - b + 1);
}

int category_rank(const std::string &c) {
	static const char *const order[] = {"Panel", "Notifications", "Wallpaper",
			"NightLight", "Idle", "Clipboard", "Pickers", "Tray", "Polkit", "Displays", nullptr};
	for (int i = 0; order[i] != nullptr; ++i)
		if (c == order[i])
			return i;
	return 100;
}

}  // namespace

namespace {

/* A whole decimal number ("12", "-0.5"), else nullopt (no hex, nan or
 * inf; at most 64 characters). */
std::optional<double> parse_number(std::string_view s) {
	return s.size() > 64 ? std::nullopt : wb::parse_number<double>(s);
}

}  // namespace

bool option_value_valid(const IntegrationOption &o, std::string_view value) {
	if (value.empty())
		return true;
	switch (o.type) {
	case OptionType::Number: {
		auto n = parse_number(value);
		return n && (!o.min || *n >= *o.min) && (!o.max || *n <= *o.max);
	}
	case OptionType::Choice:
		return std::ranges::find(o.choices, value) != o.choices.end();
	case OptionType::Switch:
		return value == "on";
	default:
		return true;
	}
}

namespace {

const std::unordered_set<std::string> kIntegrationKeys = {"Name", "Category", "Comment", "Exec", "Binary",
		"Version", "Configure", "Manages", "Page", "Kind", "Env", "Key", "FormatVersion",
		"Files", "Runs", "Reload", "Provides", "Location"};

/* "a, b ,c" */
std::vector<std::string> comma_list(const std::string &value) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start <= value.size()) {
		size_t comma = value.find(',', start);
		std::string item(trim(std::string_view(value).substr(start,
				comma == std::string::npos ? std::string::npos : comma - start)));
		if (!item.empty() && std::ranges::find(out, item) == out.end())
			out.push_back(item);
		if (comma == std::string::npos)
			break;
		start = comma + 1;
	}
	return out;
}
const std::unordered_set<std::string> kOptionKeys = {"Label", "Flag", "Hint", "Type", "Default",
		"Choices", "Min", "Max"};
const std::unordered_set<std::string> kTypeNames = {"text", "file", "folder", "image", "image-folder",
		"image-or-folder", "color", "colour", "choice", "number", "switch"};

/* "2", "1.3": the major and minor; nullopt if not a version. */
std::optional<std::pair<int, int>> format_version(std::string_view v) {
	/* Not "major" and "minor": FreeBSD's <sys/types.h> has macros so named. */
	size_t dot = v.find('.');
	std::string hi(v.substr(0, dot)), lo = dot == std::string_view::npos ? "0"
			: std::string(v.substr(dot + 1));
	auto digits = [](const std::string &s) {
		return !s.empty() && s.size() <= 6 &&
				std::ranges::all_of(s, [](unsigned char c) { return std::isdigit(c); });
	};
	if (!digits(hi) || !digits(lo))
		return std::nullopt;
	return std::make_pair(wb::parse_number<int>(hi).value_or(0), wb::parse_number<int>(lo).value_or(0));
}

}  // namespace

IntegrationCheck check_integration(std::string_view id, std::string_view text) {
	IntegrationCheck out;
	auto warn = [&out](int line, std::string msg) {
		out.problems.push_back({line, false, std::move(msg)});
	};
	auto fail = [&out](int line, std::string msg) {
		out.problems.push_back({line, true, std::move(msg)});
	};
	Integration in;
	in.id = std::string(id);
	for (unsigned char c : in.id)
		if (!std::isalnum(c) && c != '-' && c != '_' && c != '.' && c != '+') {
			warn(0, "the file's name (its id) has \"" + std::string(1, static_cast<char>(c)) +
					"\": use letters, digits, '-', '_', '.', '+'");
			break;
		}
	std::string section;
	bool in_integration = false, seen_integration = false, newer = false;
	IntegrationOption *opt = nullptr;
	std::unordered_set<std::string> keys_here, option_ids;
	std::map<std::string, int> option_line;
	std::istringstream lines{std::string(text)};
	std::string raw;
	int n = 0;
	while (std::getline(lines, raw)) {
		++n;
		std::string_view line = trim(raw);
		if (line.empty() || line[0] == '#')
			continue;
		if (line.front() == '[' && line.back() == ']') {
			section = std::string(trim(line.substr(1, line.size() - 2)));
			opt = nullptr;
			in_integration = section == "Integration";
			keys_here.clear();
			if (in_integration) {
				if (seen_integration)
					warn(n, "a second [Integration]: its keys go over the first's");
				seen_integration = true;
			} else if (section.starts_with("Option ")) {
				std::string oid(trim(section.substr(7)));
				if (option_ids.contains(oid))
					warn(n, "a second [Option " + oid + "]: only the first is used");
				option_ids.insert(oid);
				in.options.push_back({});
				in.options.back().id = oid;
				opt = &in.options.back();
				option_line[oid] = n;
			} else {
				warn(n, "unknown section [" + section + "]: ignored");
			}
			continue;
		}
		size_t eq = line.find('=');
		if (eq == std::string_view::npos) {
			warn(n, "not a Key=value line: ignored");
			continue;
		}
		std::string key(trim(line.substr(0, eq)));
		std::string value(trim(line.substr(eq + 1)));
		if (section.empty()) {
			warn(n, key + "= before any section: ignored");
			continue;
		}
		if (!in_integration && opt == nullptr)
			continue;  /* in an unknown section: said so once */
		const std::unordered_set<std::string> &known = in_integration ? kIntegrationKeys : kOptionKeys;
		if (!known.contains(key)) {
			warn(n, "unknown key " + key + "= in [" + section + "]: ignored");
			continue;
		}
		if (keys_here.contains(key) && key != "Env")
			warn(n, key + "= given again: this one is used");
		keys_here.insert(key);
		if (in_integration) {
			if (key == "Name") in.name = value;
			else if (key == "Category") in.category = value;
			else if (key == "Comment") in.comment = value;
			else if (key == "Exec") in.exec = value;
			else if (key == "Binary") in.binary = value;
			else if (key == "Version") in.version_command = value;
			else if (key == "Configure") in.configure = value;
			else if (key == "Manages") {
				in.manages_outputs = value == "outputs";
				if (value != "outputs")
					warn(n, "Manages=" + value + ": only \"outputs\" is known");
			}
			else if (key == "Page") {
				in.page = value;
				bool lua = value.size() > 4 && value.compare(value.size() - 4, 4, ".lua") == 0;
				if (lua && wb::contains(value, '/'))
					warn(n, "Page=" + value + ": a page's script is beside the file, named "
							"without a folder");
				else if (!lua && value != "wallpaper" && value != "location")
					warn(n, "Page=" + value + ": not a known page (wallpaper, location) or a .lua "
							"script; none shown");
			}
			else if (key == "Files") in.files = comma_list(value);
			else if (key == "Runs") in.runs = comma_list(value);
			else if (key == "Provides") in.provides = comma_list(value);
			else if (key == "Location") in.location = comma_list(value);
			else if (key == "Reload") {
				/* command PROGRAM ARGS, signal USR2, restart, none */
				std::vector<std::string> words;
				std::istringstream in_words(value);
				for (std::string w; in_words >> w;)
					words.push_back(w);
				std::string sig = words.size() == 2 ? words[1] : "";
				if (sig.starts_with("SIG"))
					sig = sig.substr(3);
				if (words.size() == 1 && words[0] == "none") {
					in.reload = reload::None{};
				} else if (words.size() == 1 && words[0] == "restart") {
					in.reload = reload::Restart{};
				} else if (words.size() >= 2 && words[0] == "command") {
					in.reload = reload::Command{{words.begin() + 1, words.end()}};
				} else if (words.size() == 2 && words[0] == "signal" &&
						(sig == "USR1" || sig == "USR2" || sig == "HUP")) {
					in.reload = reload::Signal{sig};
				} else {
					warn(n, "Reload=" + value + ": command PROGRAM ARGS, signal USR1, USR2 "
							"or HUP, restart, or none; ignored");
				}
			}
			else if (key == "Kind") {
				in.binding = value == "binding";
				in.input_method = value == "inputmethod";
				if (!in.binding && !in.input_method && value != "startup")
					warn(n, "Kind=" + value + ": not binding, inputmethod or startup; "
							"started with the session");
			} else if (key == "Env") {
				size_t e = value.find('=');
				if (e != std::string::npos && e > 0)
					in.env.emplace_back(value.substr(0, e), value.substr(e + 1));
				else
					warn(n, "Env=" + value + ": not NAME=VALUE; ignored");
			}
			else if (key == "Key") in.key = value;
			else if (key == "FormatVersion") {
				auto v = format_version(value);
				if (!v) {
					warn(n, "FormatVersion=" + value + ": not a version (1, 1.2); read as 1");
				} else if (v->first > kIntegrationFormat) {
					fail(n, "FormatVersion=" + value + " is newer than this version of "
							"Waybox reads (" + std::to_string(kIntegrationFormat) +
							"): the file is skipped");
					newer = true;
				}
			}
		} else {
			if (key == "Label") opt->label = value;
			else if (key == "Flag") opt->flag = value;
			else if (key == "Hint") opt->hint = value;
			else if (key == "Type") {
				opt->type = option_type_from_name(value);
				if (!kTypeNames.contains(value))
					warn(n, "Type=" + value + ": not a known type; text");
			}
			else if (key == "Default") opt->default_value = value;
			else if (key == "Choices") {
				opt->choices.clear();
				size_t start = 0;
				while (start <= value.size()) {
					size_t comma = value.find(',', start);
					std::string c(trim(std::string_view(value).substr(start,
							comma == std::string::npos ? std::string::npos : comma - start)));
					if (!c.empty() && std::ranges::find(opt->choices, c) ==
							opt->choices.end())
						opt->choices.push_back(c);
					if (comma == std::string::npos)
						break;
					start = comma + 1;
				}
			} else if (key == "Min" || key == "Max") {
				if (auto num = parse_number(value))
					(key == "Min" ? opt->min : opt->max) = num;
				else
					warn(n, key + "=" + value + ": not a number; ignored");
			}
		}
	}
	if (!seen_integration)
		fail(0, "no [Integration] section");
	else if (in.name.empty())
		fail(0, "no Name= in [Integration]");
	/* A command: some word that isn't empty ("" '' isn't one). */
	std::vector<std::string> words = split_command(in.exec);
	bool command = std::ranges::any_of(words, [](const std::string &w) { return !w.empty(); });
	if (seen_integration && in.exec.empty())
		fail(0, "no Exec= in [Integration]");
	else if (!in.exec.empty() && !command)
		fail(0, "Exec= has no command");
	if (in.binding && in.key.empty())
		warn(0, "Kind=binding without a Key=: none suggested");
	bool lua_page = in.page.size() > 4 && in.page.compare(in.page.size() - 4, 4, ".lua") == 0;
	if (!lua_page && (!in.files.empty() || !in.runs.empty()))
		warn(0, "Files= and Runs= are for a Lua page (Page=NAME.lua): ignored");
	for (const std::string &r : in.runs)
		if (wb::contains(r, '/') || wb::contains(r, ' '))
			warn(0, "Runs=" + r + ": a program's name, without a folder or arguments");
	for (const std::string &f : in.files)
		if (std::string why = file_runs_commands(f); !why.empty())
			warn(0, "Files=" + f + ": " + why + ": a page shouldn't need it");
	/* A page edits a file its command names only once the user sets it: one
	 * its own Exec= names isn't (it belongs in Files=, shown and checked). */
	if (!in.page.empty() && in.page != "wallpaper" && in.page != "location") {
		auto named = read_options(in, in.exec);
		for (const IntegrationOption &o : in.options)
			if ((o.type == OptionType::File || o.type == OptionType::Folder) &&
					named.contains(o.id) && !named[o.id].empty() &&
					std::ranges::find(in.files, named[o.id]) == in.files.end())
				warn(0, "Exec= gives " + o.flag + " " + named[o.id] + ", which isn't in Files=: "
						"its page may edit it only once the user sets it");
	}
	if (const auto *command = std::get_if<reload::Command>(&in.reload)) {
		const std::string &r = command->argv[0];
		if (wb::contains(r, '/'))
			warn(0, "Reload=command " + r + ": a program's name, without a folder");
	}
	if (std::holds_alternative<reload::Signal>(in.reload) &&
			(in.binary.empty() ? startup_name("", in.exec) : in.binary) == "waybox")
		fail(0, "Reload=signal: not to Waybox itself");
	/* Options: what's dropped or guessed, said where it's written. */
	std::unordered_set<std::string> first_seen;
	std::vector<IntegrationOption> kept;
	for (IntegrationOption &o : in.options) {
		int at = option_line[o.id];
		if (o.id.empty()) {
			warn(at, "[Option] without an id: ignored");
			continue;
		}
		if (!first_seen.insert(o.id).second)
			continue;  /* the duplicate, said above */
		if (o.flag.empty()) {
			warn(at, "[Option " + o.id + "] has no Flag=: ignored (wbconf finds and "
					"writes an option by its flag)");
			continue;
		}
		if (o.label.empty())
			o.label = o.id;
		if (o.type == OptionType::Choice && o.choices.empty()) {
			warn(at, "[Option " + o.id + "] Type=choice without Choices=: text");
			o.type = OptionType::Text;
		}
		if (!o.choices.empty() && o.type != OptionType::Choice)
			warn(at, "[Option " + o.id + "] has Choices= but isn't Type=choice: they're "
					"not offered");
		if ((o.min || o.max) && o.type != OptionType::Number)
			warn(at, "[Option " + o.id + "] has Min=/Max= but isn't Type=number: not checked");
		if (o.min && o.max && *o.min > *o.max) {
			warn(at, "[Option " + o.id + "] Min= is above Max=: neither is used");
			o.min = o.max = std::nullopt;
		}
		if (o.type == OptionType::Switch && !o.default_value.empty() &&
				o.default_value != "on" && o.default_value != "off")
			warn(at, "[Option " + o.id + "] is a switch: Default= is \"on\" or \"off\"");
		kept.push_back(std::move(o));
	}
	in.options = std::move(kept);
	std::ranges::stable_sort(out.problems, [](const IntegrationProblem &a, const IntegrationProblem &b) {
				return a.line < b.line;
			});
	bool usable = !newer && !in.name.empty() && command;
	if (!usable)
		return out;
	if (in.binary.empty())
		in.binary = startup_name("", in.exec);
	if (in.category.empty())
		in.category = "Other";
	out.integration = std::move(in);
	return out;
}

std::optional<Integration> parse_integration(std::string_view id, std::string_view text) {
	return check_integration(id, text).integration;
}

namespace {

/* A path as plainly written, "~/..." for one under `home`: "//", "/./"
 * and ".." steps resolved, so no other spelling passes for another file. */
std::string plain_path(const std::string &path, const std::string &home) {
	std::string raw = path, prefix;
	if (raw.starts_with("~/")) {
		prefix = "~";
		raw = raw.substr(1);
	}
	std::string collapsed;
	for (char c : raw)
		if (!(c == '/' && !collapsed.empty() && collapsed.back() == '/'))
			collapsed += c;
	std::string norm = fs::path(collapsed).lexically_normal().string();
	if (norm.size() > 1 && norm.back() == '/')
		norm.pop_back();
	std::string p = prefix + norm;
	if (!home.empty() && p.starts_with(home) && (p.size() == home.size() || p[home.size()] == '/'))
		p = "~" + p.substr(home.size());
	return p;
}

/* Whether `p` is inside folder `dir` (both plain). */
bool inside(const std::string &p, const std::string &dir) {
	return !dir.empty() && p.size() > dir.size() && p.starts_with(dir) && p[dir.size()] == '/';
}

}  // namespace

std::string file_runs_commands(const std::string &path, const std::string &home,
		const std::string &config_home, const std::vector<std::string> &path_dirs) {
	std::string p = plain_path(path, home);
	std::string config = plain_path(config_home.empty() ? "~/.config" : config_home, home);
	/* Waybox's own: it runs what they say (startup, rc.xml's commands,
	 * which pages are allowed). */
	if (inside(p, config + "/waybox"))
		return "Waybox runs what it says";
	/* The standards' places that start things at login. */
	for (const char *dir : {"/autostart", "/systemd/user", "/environment.d"})
		if (inside(p, config + dir))
			return "it runs at your next login";
	for (const std::string &d : path_dirs)
		if (inside(p, plain_path(d, home)))
			return "it's run in place of a program";
	return "";
}

std::string lua_page_path(const Integration &in) {
	const std::string &p = in.page;
	if (p.size() <= 4 || p.compare(p.size() - 4, 4, ".lua") != 0 || wb::contains(p, '/')
			|| in.dir.empty())
		return "";
	return in.dir + "/" + p;
}

std::vector<Integration> load_integrations(const std::vector<std::string> &dirs) {
	std::vector<Integration> out;
	std::unordered_set<std::string> seen;
	for (const std::string &dir : dirs) {
		std::error_code ec;
		std::vector<fs::path> files;
		fs::directory_iterator it(dir, ec), end;
		for (; !ec && it != end; it.increment(ec))
			if (it->path().extension() == ".integration")
				files.push_back(it->path());
		std::ranges::sort(files);
		for (const fs::path &f : files) {
			std::string id = f.stem().string();
			if (seen.contains(id))
				continue;
			std::ifstream in(f);
			std::stringstream text;
			text << in.rdbuf();
			if (auto parsed = parse_integration(id, text.str())) {
				parsed->dir = dir;
				seen.insert(id);
				out.push_back(std::move(*parsed));
			}
		}
	}
	std::ranges::stable_sort(out, [](const Integration &a, const Integration &b) {
		int ra = category_rank(a.category), rb = category_rank(b.category);
		if (ra != rb)
			return ra < rb;
		if (a.category != b.category)
			return a.category < b.category;
		return a.name < b.name;
	});
	return out;
}

std::vector<std::string> integration_dirs(const std::string &home,
		const std::string &xdg_config_home, const std::string &xdg_data_dirs,
		const std::string &installed) {
	std::vector<std::string> dirs;
	auto add = [&](const std::string &d) {
		if (!d.empty() && std::ranges::find(dirs, d) == dirs.end())
			dirs.push_back(d);
	};
	if (!xdg_config_home.empty())
		add(xdg_config_home + "/waybox/integrations");
	else if (!home.empty())
		add(home + "/.config/waybox/integrations");
	std::string data_dirs = xdg_data_dirs.empty() ? "/usr/local/share:/usr/share" : xdg_data_dirs;
	std::stringstream ss(data_dirs);
	std::string d;
	while (std::getline(ss, d, ':'))
		if (!d.empty())
			add(d + "/waybox/integrations");
	add(installed);
	return dirs;
}

std::vector<std::string> split_command(std::string_view command) {
	std::vector<std::string> words;
	std::string cur;
	bool in_word = false;
	char quote = 0;
	for (size_t i = 0; i < command.size(); ++i) {
		char c = command[i];
		if (quote == '\'') {
			if (c == '\'') quote = 0; else cur += c;
		} else if (quote == '"') {
			if (c == '"') quote = 0;
			else if (c == '\\' && i + 1 < command.size() &&
					wb::contains("\"\\$`", command[i + 1]))
				cur += command[++i];
			else cur += c;
		} else if (c == '\'' || c == '"') {
			quote = c;
			in_word = true;
		} else if (c == '\\' && i + 1 < command.size()) {
			cur += command[++i];
			in_word = true;
		} else if (c == ' ' || c == '\t' || c == '\n') {
			if (in_word) {
				words.push_back(cur);
				cur.clear();
				in_word = false;
			}
		} else {
			cur += c;
			in_word = true;
		}
	}
	if (in_word)
		words.push_back(cur);
	return words;
}

std::string join_command(const std::vector<std::string> &words) {
	std::string out;
	for (const std::string &w : words) {
		if (!out.empty())
			out += ' ';
		bool plain = !w.empty() && w.find_first_not_of(
				"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
				"-_./:=,+@%") == std::string::npos;
		if (plain) {
			out += w;
			continue;
		}
		out += '\'';
		for (char c : w) {
			if (c == '\'') out += "'\\''"; else out += c;
		}
		out += '\'';
	}
	return out;
}

namespace {

/* A shell word of a command and where it is in the text. */
struct Word {
	std::string text;
	size_t start, end;  /* [start, end) in the command */
};

/* One command of a command line: its words, those of its redirections
 * apart. */
struct SimpleCommand {
	std::vector<Word> words;
	size_t before_redirect = std::string::npos;  /* words before the first one */
};

/* The commands of a line, as a shell splits it at ; & | and line breaks.
 * nullopt where that takes more than this knows: parentheses, substituted
 * commands, a here-document, a quote that doesn't end. */
std::optional<std::vector<SimpleCommand>> split_line(std::string_view t) {
	std::vector<SimpleCommand> out(1);
	bool target = false;  /* the next word is a redirection's */
	size_t i = 0;
	while (i < t.size()) {
		char c = t[i];
		if (c == ' ' || c == '\t') {
			++i;
			continue;
		}
		if (c == '(' || c == ')')
			return std::nullopt;
		if (c == '#') {  /* a comment, to the line's end */
			i = std::min(t.find('\n', i), t.size());
			continue;
		}
		if (c == '<' || c == '>' || (c == '&' && i + 1 < t.size() && t[i + 1] == '>')) {
			size_t e = i;
			while (e < t.size() && wb::contains("<>&|", t[e]))
				++e;
			if (t.substr(i, e - i).starts_with("<<"))
				return std::nullopt;
			SimpleCommand &now = out.back();
			now.before_redirect = std::min(now.before_redirect, now.words.size());
			target = true;
			i = e;
			continue;
		}
		if (c == ';' || c == '&' || c == '|' || c == '\n') {
			++i;
			target = false;
			if (!out.back().words.empty())
				out.emplace_back();
			continue;
		}
		size_t start = i;
		char quote = 0;
		for (; i < t.size(); ++i) {
			c = t[i];
			if (quote != '\'' && (c == '`' || (c == '$' && i + 1 < t.size() && t[i + 1] == '(')))
				return std::nullopt;
			if (quote != '\'' && c == '\\') {
				if (i + 1 >= t.size() || t[i + 1] == '\n')
					return std::nullopt;
				++i;
			} else if (quote != 0) {
				if (c == quote)
					quote = 0;
			} else if (c == '\'' || c == '"') {
				quote = c;
			} else if (wb::contains(" \t\n;&|<>()", c)) {
				break;
			}
		}
		if (quote != 0)
			return std::nullopt;
		std::string_view raw = t.substr(start, i - start);
		if (std::exchange(target, false))
			continue;
		/* "2>&1": the redirection's number, not a word. */
		if (i < t.size() && (t[i] == '<' || t[i] == '>') &&
				raw.find_first_not_of("0123456789") == std::string_view::npos)
			continue;
		auto parsed = split_command(raw);
		out.back().words.push_back({parsed.empty() ? std::string() : parsed[0], start, i});
	}
	if (out.back().words.empty())
		out.pop_back();
	return out;
}

std::string_view base_name(std::string_view path) {
	return path.substr(path.rfind('/') + 1);  /* (npos + 1: all of it) */
}

/* The program's own words in a command, and where a new option goes. */
struct ProgramWords {
	std::vector<Word> args;
	size_t end = 0;
};

std::optional<ProgramWords> program_words(const Integration &in, std::string_view command) {
	auto line = split_line(command);
	if (!line || line->empty())
		return std::nullopt;
	const std::string program(base_name(in.binary));
	auto runs = [&program](const Word &w) {
		return !program.empty() && base_name(w.text) == program;
	};
	/* NAME=value before a command. */
	auto first_word = [](const SimpleCommand &c) {
		size_t i = 0;
		while (i + 1 < c.words.size() && !wb::contains(c.words[i].text.substr(0,
				c.words[i].text.find('=')), '/') && wb::contains(c.words[i].text, '='))
			++i;
		return i;
	};
	/* The command that is the program, or else has it as a word (behind a
	 * wrapper): only if there's just one. */
	const SimpleCommand *found = nullptr;
	size_t at = 0;
	int count = 0;
	for (const SimpleCommand &c : *line)
		if (!c.words.empty() && runs(c.words[first_word(c)])) {
			found = &c;
			at = first_word(c);
			++count;
		}
	if (count == 0)
		for (const SimpleCommand &c : *line)
			if (auto it = std::ranges::find_if(c.words, runs); it != c.words.end()) {
				found = &c;
				at = static_cast<size_t>(it - c.words.begin());
				++count;
			}
	if (count > 1)
		return std::nullopt;
	if (count == 0) {
		/* Another program in its place (a script of the user's): if that's
		 * all there is, and none of its words is a command line with it. */
		if (line->size() != 1)
			return std::nullopt;
		found = &line->front();
		at = first_word(*found);
		for (const Word &w : found->words)
			if (!program.empty() && w.text.find_first_of(" \t\n;&|") != std::string::npos &&
					wb::contains(w.text, program))
				return std::nullopt;
	}
	ProgramWords out;
	size_t before = std::max(at + 1, std::min(found->before_redirect, found->words.size()));
	out.end = found->words[at].end;
	for (size_t i = at + 1; i < found->words.size() && found->words[i].text != "--"; ++i) {
		out.args.push_back(found->words[i]);
		if (i < before)
			out.end = found->words[i].end;
	}
	return out;
}

/* Taken out, with the space before it. */
void erase_word(std::string &command, const Word &w) {
	size_t from = w.start;
	while (from > 0 && (command[from - 1] == ' ' || command[from - 1] == '\t'))
		--from;
	command.erase(from, w.end - from);
}

/* An option's value as a shell word: bare when it's plain (so ~ and $VAR
 * still expand, as typed), else single-quoted, but for a "~/" or "$HOME/"
 * it starts with. */
std::string value_word(const std::string &v) {
	constexpr std::string_view kPlain =
			"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
			"-_./:=,+@%~${}";
	if (!v.empty() && v.find_first_not_of(kPlain) == std::string::npos)
		return v;
	size_t slash = v.find('/');
	if ((v.starts_with('~') || v.starts_with('$')) && slash != std::string::npos &&
			slash + 1 < v.size() && v.find_first_not_of(kPlain) > slash)
		return v.substr(0, slash + 1) + join_command({v.substr(slash + 1)});
	return join_command({v});
}

}  // namespace

bool options_settable(const Integration &in, std::string_view command) {
	return program_words(in, command.empty() ? std::string_view(in.exec) : command).has_value();
}

std::map<std::string, std::string> read_options(const Integration &in,
		std::string_view command) {
	std::map<std::string, std::string> values;
	auto program = program_words(in, command);
	if (!program)
		return values;
	const std::vector<Word> &words = program->args;
	for (const IntegrationOption &o : in.options) {
		bool sw = o.type == OptionType::Switch;
		for (size_t i = 0; i + (sw ? 0 : 1) < words.size(); ++i)
			if (words[i].text == o.flag) {
				values[o.id] = sw ? "on" : words[i + 1].text;
				break;
			}
	}
	return values;
}

std::string write_options(const Integration &in, std::string_view command,
		const std::map<std::string, std::string> &values) {
	/* Only the options' values change; the rest of the command stays as
	 * it was written (quoting, ~, $VAR, pipes...). */
	std::string out(command.empty() ? std::string_view(in.exec) : command);
	for (const IntegrationOption &o : in.options) {
		auto it = values.find(o.id);
		std::string value = it != values.end() ? it->second : "";
		auto program = program_words(in, out);
		if (!program)
			return out;
		const std::vector<Word> &words = program->args;
		bool sw = o.type == OptionType::Switch;
		size_t at = 0;
		while (at < words.size() && words[at].text != o.flag)
			++at;
		bool there = at + (sw ? 0 : 1) < words.size();
		if (there && value.empty()) {
			if (!sw)
				erase_word(out, words[at + 1]);
			erase_word(out, words[at]);
		} else if (there && !sw && words[at + 1].text != value) {
			out.replace(words[at + 1].start, words[at + 1].end - words[at + 1].start,
					value_word(value));
		} else if (!there && !value.empty()) {
			out.insert(program->end, " " + o.flag + (sw ? "" : " " + value_word(value)));
		}
	}
	return out;
}

const Integration *match_integration(const std::vector<Integration> &all,
		std::string_view name, std::string_view command) {
	if (const Integration *in = find_ptr(all, name, &Integration::id))
		return in;
	std::string program = startup_name("", command);
	return program.empty() ? nullptr : find_ptr(all, program, &Integration::binary);
}

std::string version_from_output(std::string_view output) {
	size_t i = 0;
	while (i < output.size()) {
		/* A word: up to whitespace, or punctuation that ends a version. */
		while (i < output.size() && std::string_view(" \t\r\n(),;:\"'").find(output[i]) !=
				std::string_view::npos)
			++i;
		size_t start = i;
		while (i < output.size() && std::string_view(" \t\r\n(),;:\"'").find(output[i]) ==
				std::string_view::npos)
			++i;
		std::string_view w = output.substr(start, i - start);
		if (!w.empty() && (w[0] == 'v' || w[0] == 'V'))
			w.remove_prefix(1);
		/* digits, a dot, a digit: 1.2, 0.15.0, 14.0.0-rc1 */
		size_t d = 0;
		while (d < w.size() && std::isdigit(static_cast<unsigned char>(w[d])))
			++d;
		if (d > 0 && d + 1 < w.size() && w[d] == '.' &&
				std::isdigit(static_cast<unsigned char>(w[d + 1]))) {
			while (!w.empty() && (w.back() == '.' || w.back() == '-'))
				w.remove_suffix(1);
			return std::string(w);
		}
	}
	return "";
}

ProgramStatus program_status(bool installed, bool running, bool in_script,
		bool switched_on) {
	ProgramStatus st;
	st.not_installed = !installed;
	st.running = installed && running;
	st.twice = in_script && switched_on;
	st.from_script = in_script && !switched_on;
	return st;
}

}  // namespace wb
