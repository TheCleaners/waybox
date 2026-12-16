#include "waybox/launch_options.hpp"

#include <algorithm>

#include "waybox/ini_doc.hpp"

namespace wb::launch {

namespace {

constexpr std::string_view kEntry = "Desktop Entry";
constexpr std::string_view kActionPrefix = "Desktop Action ";
constexpr std::string_view kEnvPrefix = "Environment.";

bool blank(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

std::string_view trim(std::string_view s) {
	while (!s.empty() && blank(s.front()))
		s.remove_prefix(1);
	while (!s.empty() && blank(s.back()))
		s.remove_suffix(1);
	return s;
}

/* A value with the spec's string escapes undone, and where each of its
 * characters came from in the value as written (at[size]: the end). */
struct Unescaped {
	std::string text;
	std::vector<size_t> at;
};

Unescaped unescape(std::string_view raw) {
	Unescaped u;
	for (size_t i = 0; i < raw.size(); ++i) {
		u.at.push_back(i);
		if (raw[i] != '\\' || i + 1 == raw.size()) {
			u.text += raw[i];
			continue;
		}
		switch (raw[i + 1]) {
		case 's': u.text += ' '; break;
		case 'n': u.text += '\n'; break;
		case 't': u.text += '\t'; break;
		case 'r': u.text += '\r'; break;
		case '\\': u.text += '\\'; break;
		default:
			u.text += '\\';  /* not one of them: kept as written */
			continue;
		}
		++i;
	}
	u.at.push_back(raw.size());
	return u;
}

/* Text as a string value writes it (the reverse of unescape). */
std::string escape(std::string_view s) {
	std::string out;
	for (char c : s) {
		switch (c) {
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\t': out += "\\t"; break;
		case '\r': out += "\\r"; break;
		default: out += c; break;
		}
	}
	return out;
}

struct Word {
	size_t begin = 0, end = 0;  /* in the unescaped text */
	std::string value;          /* its quoting undone */
};

/* Exec's arguments (the spec's quoting: "..." with \" \` \$ \\ inside);
 * nullopt for an unterminated quote. */
std::optional<std::vector<Word>> exec_words(std::string_view u) {
	std::vector<Word> out;
	size_t i = 0;
	while (true) {
		while (i < u.size() && blank(u[i]))
			++i;
		if (i == u.size())
			return out;
		Word w;
		w.begin = i;
		bool quoted = false;
		while (i < u.size() && (quoted || !blank(u[i]))) {
			char c = u[i];
			if (c == '"') {
				quoted = !quoted;
				++i;
			} else if (quoted && c == '\\' && i + 1 < u.size()) {
				w.value += u[i + 1];
				i += 2;
			} else {
				w.value += c;
				++i;
			}
		}
		if (quoted)
			return std::nullopt;
		w.end = i;
		out.push_back(std::move(w));
	}
}

bool assignment(std::string_view w) {
	size_t eq = w.find('=');
	return eq != std::string_view::npos && env_name_ok(w.substr(0, eq));
}

/* Which word runs: the first, or for "env [VAR=value...] program ..."
 * (env's own options aside) the program env runs, and so on. */
size_t program_index(const std::vector<Word> &words) {
	size_t k = 0;
	auto base = [](const std::string &w) {
		size_t slash = w.rfind('/');
		return slash == std::string::npos ? w : w.substr(slash + 1);
	};
	while (k < words.size() && base(words[k].value) == "env") {
		size_t j = k + 1;
		while (j < words.size() && assignment(words[j].value))
			++j;
		if (j == words.size() || words[j].value.starts_with("-"))
			break;  /* env's options, or nothing to run: env it is */
		k = j;
	}
	return k;
}

/* For a Flatpak (`flatpak`: its app id), the word after the program that
 * is that id ("flatpak run ... org.example.App @@u %U @@"): flatpak run
 * gives the app what follows it. npos if none is. */
size_t app_id_index(const std::vector<Word> &words, std::string_view flatpak) {
	if (flatpak.empty())
		return std::string::npos;
	for (size_t j = program_index(words) + 1; j < words.size(); ++j)
		if (words[j].value == flatpak)
			return j;
	return std::string::npos;
}

/* Where the arguments go in the value as written: after the program's
 * word, or a Flatpak's app id; nullopt if it can't be read. */
std::optional<size_t> args_at(std::string_view exec, std::string_view flatpak) {
	Unescaped u = unescape(exec);
	std::optional<std::vector<Word>> words = exec_words(u.text);
	if (!words || words->empty())
		return std::nullopt;
	size_t id = app_id_index(*words, flatpak);
	return u.at[(*words)[id != std::string::npos ? id : program_index(*words)].end];
}

/* " word word": the arguments as inserted after the program ("" none). */
std::string args_text(const Options &o) {
	std::optional<std::vector<std::string>> words = split_args(o.args);
	std::string out;
	if (words)
		for (const std::string &w : *words)
			out += " " + exec_word(w);
	return out;
}

/* "env VAR=value ... ": the environment as put in front ("" none). */
std::string env_text(const Options &o) {
	if (o.env.empty())
		return "";
	std::string out = "env";
	for (const auto &[name, value] : o.env)
		out += " " + exec_word(name + "=" + value);
	return out + " ";
}

/* Whether `exec` has `text` at `at`, a whole word's worth: then the end,
 * or a blank (written as itself or as an escape). */
bool has_at(std::string_view exec, size_t at, std::string_view text) {
	if (!exec.substr(at).starts_with(text))
		return false;
	std::string_view rest = exec.substr(at + text.size());
	return rest.empty() || blank(rest[0]) || (rest.size() > 1 && rest[0] == '\\' &&
			std::string_view("sntr").find(rest[1]) != std::string_view::npos);
}

bool exec_section(std::string_view section) {
	return section == kEntry || section.starts_with(kActionPrefix);
}

/* Every Exec of the entry through `change`; the text as it was if none
 * changed. */
template <typename F>
std::string each_exec(std::string_view text, F change) {
	ini::Document d = ini::Document::parse(text);
	std::string flatpak = unescape(d.get(kEntry, "X-Flatpak").value_or("")).text;
	bool changed = false;
	for (const std::string &section : d.sections()) {
		if (!exec_section(section))
			continue;
		std::optional<std::string> exec = d.get(section, "Exec");
		if (!exec)
			continue;
		std::optional<std::string> now = change(*exec, flatpak);
		if (now && *now != *exec) {
			d.set(section, "Exec", *now);
			changed = true;
		}
	}
	return changed ? d.text() : std::string(text);
}

}  // namespace

bool Options::empty() const {
	return env.empty() && trim(args).empty();
}

std::optional<std::vector<std::string>> split_args(std::string_view typed) {
	std::vector<std::string> out;
	std::string w;
	bool in_word = false;
	for (size_t i = 0; i < typed.size(); ++i) {
		char c = typed[i];
		if (blank(c)) {
			if (in_word)
				out.push_back(w);
			w.clear();
			in_word = false;
		} else if (c == '\'') {
			size_t end = typed.find('\'', i + 1);
			if (end == std::string_view::npos)
				return std::nullopt;
			w += typed.substr(i + 1, end - i - 1);
			in_word = true;
			i = end;
		} else if (c == '"') {
			in_word = true;
			for (++i;; ++i) {
				if (i >= typed.size())
					return std::nullopt;
				if (typed[i] == '"')
					break;
				if (typed[i] == '\\' && i + 1 < typed.size() &&
						std::string_view("\"\\$`").find(typed[i + 1]) != std::string_view::npos)
					++i;
				w += typed[i];
			}
		} else if (c == '\\' && i + 1 < typed.size()) {
			w += typed[++i];
			in_word = true;
		} else {
			w += c;
			in_word = true;
		}
	}
	if (in_word)
		out.push_back(w);
	return out;
}

bool env_name_ok(std::string_view name) {
	if (name.empty() || (name[0] >= '0' && name[0] <= '9'))
		return false;
	return std::ranges::all_of(name, [](char c) {
		return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
				c == '_';
	});
}

Problem options_problem(const Options &o) {
	if (!split_args(o.args))
		return {Problem::Kind::Quote, ""};
	for (const auto &[name, value] : o.env)
		if (!env_name_ok(name))
			return {Problem::Kind::EnvName, name};
	return {};
}

std::string exec_word(std::string_view word) {
	/* The spec's reserved characters: an argument with any is quoted. */
	constexpr std::string_view kReserved = " \t\n\"'\\><~|&;$*?#()`";
	bool quote = word.empty() || word.find_first_of(kReserved) != std::string_view::npos;
	std::string w;
	if (quote)
		w += '"';
	for (char c : word) {
		if (quote && (c == '"' || c == '`' || c == '$' || c == '\\'))
			w += '\\';
		w += c;
		if (c == '%')
			w += '%';
	}
	if (quote)
		w += '"';
	return escape(w);
}

bool flatpak_runs_id(std::string_view exec, std::string_view app_id) {
	std::optional<std::vector<Word>> words = exec_words(unescape(exec).text);
	return !app_id.empty() && words && !words->empty() &&
			app_id_index(*words, app_id) != std::string::npos;
}

std::optional<std::string> exec_with(std::string_view exec, const Options &o,
		std::string_view flatpak) {
	std::optional<size_t> end = args_at(exec, flatpak);
	if (!end)
		return std::nullopt;
	std::string out(exec);
	std::string args = args_text(o);
	if (!args.empty() && !has_at(out, *end, args))
		out.insert(*end, args);
	std::string env = env_text(o);
	if (!env.empty() && !out.starts_with(env))
		out = env + out;
	return out;
}

std::string exec_without(std::string_view exec, const Options &o, std::string_view flatpak) {
	std::string out(exec);
	std::string env = env_text(o);
	if (!env.empty() && out.starts_with(env))
		out.erase(0, env.size());
	std::string args = args_text(o);
	if (std::optional<size_t> end = args_at(out, flatpak); end && !args.empty() &&
			has_at(out, *end, args))
		out.erase(*end, args.size());
	return out;
}

std::string exec_shown(std::string_view exec) {
	return unescape(exec).text;
}

std::string entry_with(std::string_view text, const Options &o) {
	return each_exec(text, [&o](const std::string &exec, const std::string &flatpak) {
		return exec_with(exec, o, flatpak);
	});
}

std::string entry_without(std::string_view text, const Options &o) {
	return each_exec(text, [&o](const std::string &exec, const std::string &flatpak) {
		return std::optional<std::string>(exec_without(exec, o, flatpak));
	});
}

std::string entry_exec(std::string_view text) {
	return ini::Document::parse(text).get(kEntry, "Exec").value_or("");
}

int entry_action_count(std::string_view text) {
	ini::Document d = ini::Document::parse(text);
	int n = 0;
	for (const std::string &section : d.sections())
		if (section.starts_with(kActionPrefix) && d.get(section, "Exec"))
			++n;
	return n;
}

std::optional<Marker> marker(std::string_view text) {
	ini::Document d = ini::Document::parse(text);
	std::optional<std::string> source = d.get(kEntry, kSourceKey);
	if (!source)
		return std::nullopt;
	return Marker{unescape(*source).text, d.get(kEntry, kHashKey).value_or("")};
}

std::string generate(std::string_view source_text, const std::string &source_path,
		const std::string &source_hash, const Options &o) {
	ini::Document d = ini::Document::parse(entry_with(source_text, o));
	d.set(kEntry, kSourceKey, escape(source_path));
	d.set(kEntry, kHashKey, source_hash);
	return d.text();
}

const char *mode_name(Mode m) {
	return m == Mode::InPlace ? "in-place" : "generated";
}

std::optional<Mode> mode_from(std::string_view name) {
	if (name == "generated")
		return Mode::Generated;
	if (name == "in-place")
		return Mode::InPlace;
	return std::nullopt;
}

Step plan(const Files &f, const std::optional<Options> &before, const Options &want) {
	using K = Step::Kind;
	bool removing = want.empty();
	if (f.user) {
		if (std::optional<Marker> m = marker(*f.user)) {
			/* Ours: built again from the source, or gone with the options
			 * (or with the source: it would stand for nothing). */
			if (removing || !f.source)
				return {K::Delete, "", std::nullopt};
			bool fresh = m->source == f.source_path && m->hash == f.source_hash &&
					entry_with(*f.user, want) == *f.user;
			std::string text = generate(*f.source, f.source_path, f.source_hash, want);
			if (fresh || text == *f.user)
				return {K::Nothing, "", Mode::Generated};
			return {K::Write, std::move(text), Mode::Generated};
		}
		/* The user's own (or the app's): changed where it is. */
		std::string text = *f.user;
		if (before && (removing || *before != want))
			text = entry_without(text, *before);
		if (!removing)
			text = entry_with(text, want);
		std::optional<Mode> mode = removing ? std::nullopt : std::optional(Mode::InPlace);
		if (text == *f.user)
			return {K::Nothing, "", mode};
		return {K::Write, std::move(text), mode};
	}
	if (removing || !f.source)
		return {K::Nothing, "", std::nullopt};
	return {K::Write, generate(*f.source, f.source_path, f.source_hash, want), Mode::Generated};
}

std::string summary(const Options &o) {
	std::string out;
	for (const auto &[name, value] : o.env)
		out += (out.empty() ? "" : " ") + name + "=" + value;
	std::string_view args = trim(o.args);
	if (!args.empty())
		out += (out.empty() ? "" : " ") + std::string(args);
	return out;
}

std::map<std::string, Stored> parse_store(std::string_view text) {
	ini::Document d = ini::Document::parse(text);
	std::map<std::string, Stored> out;
	for (const std::string &section : d.sections()) {
		if (section.empty())
			continue;
		Stored s;
		for (const auto &[key, value] : d.entries(section)) {
			if (key == "Arguments")
				s.options.args = value;
			else if (key.starts_with(kEnvPrefix) && env_name_ok(key.substr(kEnvPrefix.size())))
				s.options.env[key.substr(kEnvPrefix.size())] = value;
			else if (key == "Mode")
				s.mode = mode_from(value);
		}
		if (!s.options.empty())
			out[section] = std::move(s);
	}
	return out;
}

std::string store_text(std::string_view old, const std::map<std::string, Stored> &entries) {
	ini::Document d = ini::Document::parse(!old.empty() ? old
			: "# Launch options set in wbconf: for each application (by its desktop\n"
			  "# file's name), arguments placed right after its program and environment\n"
			  "# variables. wbconf applies them through $XDG_DATA_HOME/applications;\n"
			  "# see waybox(5), LAUNCH OPTIONS.\n");
	for (const std::string &section : d.sections())
		if (!section.empty() && !entries.contains(section))
			d.remove_section(section);
	for (const auto &[id, s] : entries) {
		std::string args(trim(s.options.args));
		for (const auto &[key, value] : d.entries(id)) {
			bool stale = (key == "Arguments" && args.empty()) || (key == "Mode" && !s.mode) ||
					(key.starts_with(kEnvPrefix) &&
					 !s.options.env.contains(key.substr(kEnvPrefix.size())));
			if (stale)
				d.remove(id, key);
		}
		if (!args.empty())
			d.set(id, "Arguments", args);
		for (const auto &[name, value] : s.options.env)
			d.set(id, std::string(kEnvPrefix) + name, value);
		if (s.mode)
			d.set(id, "Mode", mode_name(*s.mode));
	}
	return d.text();
}

}  // namespace wb::launch
