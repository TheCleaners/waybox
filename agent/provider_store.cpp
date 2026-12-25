/*
 * Manifests and the user's answers about them (provider_store.hpp).
 */
#include "provider_store.hpp"
#include "json_schema.hpp"

#include <glib.h>
#include <glib/gstdio.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <map>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

#include "waybox/glib_ptr.hpp"
#include "waybox/ini_doc.hpp"

namespace wb::agent {

namespace {

constexpr std::string_view kSection = "Provider ";
constexpr std::string_view kInterface = "org.freedesktop.AgentProvider1";
constexpr std::string_view kEntry = "Desktop Entry";

std::string read_text(const std::string &path) {
	wb::GCharPtr text;
	gsize len = 0;
	if (!g_file_get_contents(path.c_str(), wb::out_ptr(text), &len, nullptr))
		return {};
	return std::string(text.get(), len);
}

}  // namespace

std::string manifest_digest(const std::string &text) {
	wb::GCharPtr sum(g_compute_checksum_for_data(G_CHECKSUM_SHA256,
			reinterpret_cast<const guchar *>(text.data()), text.size()));
	return std::string("sha256:") + sum.get();
}

namespace {

/* The language of a translated line ("Name[de]=…": "de"), or "". A line the
 * manifest's reader takes as a group's header (" [Tool x=y]": blanks around
 * it) is no translation, whatever it looks like. */
std::string_view line_language(std::string_view line) {
	constexpr std::string_view kBlank = " \t\r";
	if (size_t from = line.find_first_not_of(kBlank); from != std::string_view::npos && line[from] == '[' &&
			line[line.find_last_not_of(kBlank)] == ']')
		return {};
	size_t eq = line.find('=');
	if (eq == std::string_view::npos || line.starts_with('#') || line.starts_with('['))
		return {};
	std::string_view key = line.substr(0, eq);
	while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
		key.remove_suffix(1);
	size_t open = key.find('[');
	if (open == std::string_view::npos || open == 0 || !key.ends_with(']'))
		return {};
	return key.substr(open + 1, key.size() - open - 2);
}

/* "Tool3" or "Tool3-KEY": the tool's number and its key ("" for the name);
 * nullopt: neither. */
std::optional<std::pair<unsigned, std::string_view>> tool_key(std::string_view key) {
	constexpr std::string_view kTool = "Tool";
	if (!key.starts_with(kTool))
		return std::nullopt;
	key.remove_prefix(kTool.size());
	const size_t digits = std::min(key.find_first_not_of("0123456789"), key.size());
	unsigned number = 0;
	if (digits == 0 || digits > 4 || key.front() == '0' ||
			std::from_chars(key.data(), key.data() + digits, number).ec != std::errc())
		return std::nullopt;
	key.remove_prefix(digits);
	if (key.empty())
		return std::pair{number, key};
	if (key.front() != '-' || key.size() == 1)
		return std::nullopt;
	return std::pair{number, key.substr(1)};
}

/* A tool's name as MCP has them. */
bool valid_tool_name(std::string_view name) {
	return !name.empty() && name.size() <= 128 && std::ranges::all_of(name, [](char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
				c == '_' || c == '-' || c == '.';
	});
}

/* A desktop file's numbered tools, as a manifest has them ([Tool NAME]). */
struct NumberedTool {
	std::string name, keys;
};

}  // namespace

std::string approval_digest(const std::string &text, const std::vector<std::string> &languages) {
	std::string kept;
	for (size_t at = 0; at < text.size();) {
		size_t nl = text.find('\n', at);
		std::string_view line = std::string_view(text).substr(at, nl == std::string::npos ? std::string::npos : nl - at);
		std::string_view lang = line_language(line);
		if (lang.empty() || std::ranges::find(languages, lang) != languages.end()) {
			kept += line;
			kept += '\n';
		}
		if (nl == std::string::npos)
			break;
		at = nl + 1;
	}
	return manifest_digest(kept);
}

std::vector<std::string> translated_languages(const std::string &text) {
	std::vector<std::string> out;
	for (size_t at = 0; at < text.size();) {
		size_t nl = text.find('\n', at);
		std::string_view line = std::string_view(text).substr(at, nl == std::string::npos ? std::string::npos : nl - at);
		if (std::string_view lang = line_language(line);
				!lang.empty() && std::ranges::find(out, lang) == out.end())
			out.emplace_back(lang);
		if (nl == std::string::npos)
			break;
		at = nl + 1;
	}
	return out;
}

std::vector<std::string> user_languages(const std::vector<std::string> &language_names) {
	std::vector<std::string> out;
	for (const std::string &l : language_names)
		if (!l.empty() && l != "C" && l != "POSIX" && !l.starts_with("C.") &&
				std::ranges::find(out, l) == out.end())
			out.push_back(l);
	return out;
}

std::vector<ManifestFile> discover_manifests(const std::string &data_home,
		const std::vector<std::string> &data_dirs) {
	namespace fs = std::filesystem;
	std::vector<std::string> dirs;
	if (!data_home.empty())
		dirs.push_back(data_home);
	dirs.insert(dirs.end(), data_dirs.begin(), data_dirs.end());
	std::vector<ManifestFile> out;
	std::unordered_set<std::string> seen;
	for (const std::string &dir : dirs) {
		std::error_code ec;
		std::vector<fs::path> files;
		for (const fs::directory_entry &e : fs::directory_iterator(fs::path(dir) / "agents" / "tools", ec))
			if (e.path().extension() == ".ini" && e.is_regular_file(ec))
				files.push_back(e.path());
		std::ranges::sort(files);  /* (a steady order: the listing's isn't) */
		for (const fs::path &f : files) {
			if (f.filename() == "settings.ini" || !seen.insert(f.filename().string()).second)
				continue;
			ManifestFile m;
			m.path = f.string();
			m.text = read_text(m.path);
			m.digest = manifest_digest(m.text);
			m.manifest = read_manifest(m.text);
			out.push_back(std::move(m));
		}
	}
	return out;
}

std::optional<ManifestFile> sandboxed_manifest(const std::string &app_id, const std::string &path,
		const std::string &desktop_text) {
	if (desktop_text.find(kInterface) == std::string::npos)
		return std::nullopt;  /* (most desktop files: not worth parsing) */
	auto doc = ini::Document::parse(desktop_text);
	const std::string implements = doc.get(kEntry, "Implements").value_or("");
	const std::string flatpak = doc.get(kEntry, "X-Flatpak").value_or("");
	bool named = std::ranges::any_of(implements | std::views::split(';'), [](auto part) {
		return std::string_view(part.begin(), part.end()) == kInterface;
	});
	if (!named || flatpak.empty())
		return std::nullopt;

	/* The manifest alone, as an .ini has it. Exec= is left out: Flatpak
	 * may add one, and nothing of the app's is ever run on the host. */
	std::string text = std::format("# {} (Flatpak)\n[Provider]\n", app_id);
	auto keys = doc.entries(kInterface);
	auto has = [&](std::string_view key) {
		return std::ranges::any_of(keys, [&](const auto &kv) { return kv.first == key; });
	};
	std::map<unsigned, NumberedTool> tools;
	std::string tools_error;
	for (const auto &[k, v] : keys) {
		if (auto t = tool_key(k)) {
			auto &[number, key] = *t;
			if (key.empty())
				tools[number].name = v;
			else
				tools[number].keys += std::format("{}={}\n", key, v);
		} else if (k != "Exec") {
			text += std::format("{}={}\n", k, v);
		}
	}
	const bool own_name = has("Name"), own_icon = has("Icon");
	for (const auto &[k, v] : doc.entries(kEntry))
		if ((!own_name && (k == "Name" || k.starts_with("Name["))) || (!own_icon && k == "Icon"))
			text += std::format("{}={}\n", k, v);
	std::unordered_set<std::string_view> names;
	for (const auto &[number, t] : tools) {
		if (!valid_tool_name(t.name))
			tools_error = t.name.empty() ? std::format("Tool{0}-…= without Tool{0}=, its name", number)
					: std::format("Tool{}={}: a name has letters, digits, _, - and .", number, t.name);
		else if (!names.insert(t.name).second)
			tools_error = std::format("Tool{}={}: another has that name", number, t.name);
		if (!tools_error.empty())
			break;
		text += std::format("\n[Tool {}]\n{}", t.name, t.keys);
	}
	const std::vector<std::string> sections = doc.sections();
	const bool ui = std::ranges::find(sections, "UI") != sections.end();

	ManifestFile m;
	m.path = path;
	m.digest = manifest_digest(text);
	m.manifest = read_manifest(text);
	m.text = std::move(text);
	m.app_id = app_id;
	std::string &error = m.manifest.error;
	if (flatpak != app_id)
		error = std::format("exported by {} (X-Flatpak=), not by {}", flatpak, app_id);
	else if (!error.empty())
		return m;  /* (as read_manifest says) */
	else if (m.manifest.id != app_id)
		error = std::format("its Id is {}, not its app id, {}", m.manifest.id, app_id);
	else if (m.manifest.mode != "registers")
		error = "a sandboxed provider connects through the Agent portal: Mode=registers";
	else if (!tools_error.empty())
		error = tools_error;
	else if (ui)
		error = "[UI]: a sandboxed UI provider isn't supported by this version of the hub";
	else if (m.manifest.tools.empty())
		error = "it names no tools (Tool1=NAME, Tool1-Sensitivity=… in the interface's group)";
	return m;
}

std::vector<ManifestFile> discover_sandboxed_manifests(const std::string &data_home,
		const std::vector<std::string> &data_dirs) {
	namespace fs = std::filesystem;
	std::vector<std::string> dirs;
	if (!data_home.empty())
		dirs.push_back(data_home);
	dirs.insert(dirs.end(), data_dirs.begin(), data_dirs.end());
	std::vector<ManifestFile> out;
	std::unordered_map<std::string, size_t> at;  /* app id → its place in `out` */
	for (const std::string &dir : dirs) {
		std::error_code ec;
		std::vector<fs::path> files;
		for (const fs::directory_entry &e : fs::directory_iterator(fs::path(dir) / "applications", ec))
			if (e.path().extension() == ".desktop" && e.is_regular_file(ec))
				files.push_back(e.path());
		std::ranges::sort(files);  /* (a steady order: the listing's isn't) */
		for (const fs::path &f : files) {
			std::string app_id = f.stem().string();
			auto seen = at.find(app_id);
			if (seen != at.end() && out[seen->second].manifest.error.empty())
				continue;
			auto m = sandboxed_manifest(app_id, f.string(), read_text(f.string()));
			if (!m)
				continue;
			if (seen == at.end()) {
				at.emplace(app_id, out.size());
				out.push_back(std::move(*m));
			} else if (m->manifest.error.empty()) {
				out[seen->second] = std::move(*m);
			}
		}
	}
	return out;
}

void Approvals::load(const std::string &path) {
	path_ = path;
	by_id_.clear();
	auto doc = ini::Document::parse(read_text(path));
	for (const std::string &sec : doc.sections()) {
		if (!sec.starts_with(kSection))
			continue;
		Said s;
		s.approved = doc.get(sec, "State").value_or("") == "approved";
		s.digest = doc.get(sec, "Digest").value_or("");
		s.definitions = doc.get(sec, "Definitions").value_or("");
		s.token = doc.get(sec, "Token").value_or("");
		std::string langs = doc.get(sec, "Languages").value_or("");
		for (size_t at = 0; at < langs.size();) {
			size_t semi = langs.find(';', at);
			if (std::string one = langs.substr(at, semi == std::string::npos ? std::string::npos : semi - at);
					!one.empty())
				s.languages.push_back(one);
			if (semi == std::string::npos)
				break;
			at = semi + 1;
		}
		by_id_[sec.substr(kSection.size())] = s;
	}
}

bool Approvals::save(std::string *error) const {
	auto doc = ini::Document::parse("# Providers the user approved or refused, each for the manifest\n"
			"# it was shown (its digest): written by the hub.\n");
	for (const auto &[id, s] : by_id_) {
		std::string sec = std::string(kSection) + id;
		doc.set(sec, "State", s.approved ? "approved" : "refused");
		doc.set(sec, "Digest", s.digest);
		if (!s.definitions.empty())
			doc.set(sec, "Definitions", s.definitions);
		if (!s.token.empty())
			doc.set(sec, "Token", s.token);
		if (!s.languages.empty()) {
			std::string langs;
			for (const std::string &l : s.languages)
				langs += l + ";";
			doc.set(sec, "Languages", langs);
		}
	}
	wb::GCharPtr dir(g_path_get_dirname(path_.c_str()));
	g_mkdir_with_parents(dir.get(), 0700);
	std::string text = doc.text();
	wb::GErrorPtr err;
	if (g_file_set_contents_full(path_.c_str(), text.c_str(), static_cast<gssize>(text.size()),
			G_FILE_SET_CONTENTS_CONSISTENT, 0600, wb::out_ptr(err)))
		return true;
	if (error != nullptr)
		*error = err->message;
	return false;
}

Approvals::State Approvals::state(const std::string &id, const std::string &digest) const {
	auto it = by_id_.find(id);
	if (it == by_id_.end() || it->second.digest != digest)
		return State::Pending;
	return it->second.approved ? State::Approved : State::Refused;
}

void Approvals::approve(const std::string &id, const std::string &digest) {
	by_id_[id] = Said{true, digest, {}, {}, {}};
}

void Approvals::reapprove(const std::string &id, const std::string &digest) {
	if (auto it = by_id_.find(id); it != by_id_.end() && it->second.approved)
		it->second.digest = digest;
}

std::optional<std::vector<std::string>> Approvals::languages(const std::string &id) const {
	auto it = by_id_.find(id);
	if (it == by_id_.end())
		return std::nullopt;
	return it->second.languages;
}

void Approvals::set_languages(const std::string &id, const std::vector<std::string> &languages) {
	if (auto it = by_id_.find(id); it != by_id_.end())
		it->second.languages = languages;
}

void Approvals::refuse(const std::string &id, const std::string &digest) {
	by_id_[id] = Said{false, digest, {}, {}, {}};
}

void Approvals::forget(const std::string &id) {
	by_id_.erase(id);
}

std::string Approvals::definitions(const std::string &id) const {
	auto it = by_id_.find(id);
	return it != by_id_.end() ? it->second.definitions : std::string();
}

void Approvals::pin_definitions(const std::string &id, const std::string &digest) {
	if (auto it = by_id_.find(id); it != by_id_.end())
		it->second.definitions = digest;
}

std::string Approvals::token_hash(const std::string &id) const {
	auto it = by_id_.find(id);
	return it != by_id_.end() ? it->second.token : std::string();
}

void Approvals::set_token_hash(const std::string &id, const std::string &hash) {
	if (auto it = by_id_.find(id); it != by_id_.end())
		it->second.token = hash;
}

namespace {

/* A schema as it's meant: a local $ref followed (Pydantic's are), a few
 * deep at most. */
const json::Value &followed(const json::Value &root, const json::Value &schema) {
	const json::Value *at = &schema;
	for (int i = 0; i < 8; ++i) {
		const json::Value *r = at->get("$ref");
		const json::Value *target = r && r->string() ? schema_resolve(root, *r->string()) : nullptr;
		if (target == nullptr || target == at)
			break;
		at = target;
	}
	return *at;
}

void argument_fields_of(const json::Value &root, const json::Value &raw, int depth, json::Array &out,
		size_t &more, size_t max) {
	const json::Value &schema = followed(root, raw);
	const json::Value *props = schema.get("properties");
	if (props == nullptr || props->object() == nullptr || depth > 6)
		return;
	std::vector<std::string> required;
	if (const json::Value *r = schema.get("required"); r && r->array())
		for (const json::Value &v : *r->array())
			if (v.string())
				required.push_back(*v.string());
	for (const auto &[name, given] : *props->object()) {
		if (out.size() >= max) {
			++more;
			continue;
		}
		/* (its own description first: what it says of it here) */
		const json::Value &p = followed(root, given);
		std::string type = p.str("type");
		if (const json::Value *t = p.get("type"); t && t->array()) {
			type.clear();
			for (const json::Value &e : *t->array())
				if (e.string())
					type += (type.empty() ? "" : " or ") + *e.string();
		}
		json::Object f{{"name", name}, {"depth", static_cast<double>(depth)},
				{"type", type.empty() ? "any" : type},
				{"required", std::ranges::find(required, name) != required.end()}};
		if (std::string d = given.str("description", p.str("description")); !d.empty())
			f["description"] = d;
		if (const json::Value *e = p.get("enum"); e && e->array()) {
			json::Array values;
			for (const json::Value &v : *e->array())
				values.push_back(v.string() ? *v.string() : json::dump(v));
			f["values"] = std::move(values);
		}
		out.push_back(std::move(f));
		argument_fields_of(root, p, depth + 1, out, more, max);
		if (const json::Value *items = p.get("items"))
			argument_fields_of(root, *items, depth + 1, out, more, max);
	}
}

}  // namespace

json::Array argument_fields(const json::Value &input_schema, size_t max, size_t *more) {
	json::Array out;
	size_t left = 0;
	argument_fields_of(input_schema, input_schema, 0, out, left, max);
	if (more != nullptr)
		*more = left;
	return out;
}

std::vector<std::string> argument_lines(const json::Value &input_schema, size_t max) {
	std::vector<std::string> out;
	size_t more = 0;
	for (const json::Value &f : argument_fields(input_schema, max, &more)) {
		auto depth = static_cast<size_t>(*f.get("depth")->number());
		std::string line = std::string(2 + 2 * depth, ' ') + f.str("name") + " (" + f.str("type") +
				(f.get("required")->boolean() && *f.get("required")->boolean() ? ", required" : "") + ")";
		if (std::string d = f.str("description"); !d.empty())
			line += ": " + d;
		if (const json::Value *v = f.get("values"); v && v->array()) {
			std::string values;
			for (const json::Value &e : *v->array())
				values += (values.empty() ? "" : ", ") + (e.string() ? *e.string() : "");
			line += " (one of: " + values + ")";
		}
		out.push_back(std::move(line));
	}
	if (more > 0)
		out.push_back("  \u2026 " + std::to_string(more) + " more");
	if (out.empty())
		out.push_back("  (no arguments)");
	return out;
}

namespace {

/* `lead`: what comes before the value on its line; `tail`: after it. */
void json_lines_of(const json::Value &v, int depth, const std::string &lead, const std::string &tail,
		std::vector<std::string> &out) {
	/* (deeper ones line up: the text stays within a few times its size) */
	const std::string pad(static_cast<size_t>(2 * std::min(depth, 8)), ' ');
	size_t n = v.object() != nullptr ? v.object()->size() : v.array() != nullptr ? v.array()->size() : 0;
	/* (a list of plain values, short: on its line) */
	bool plain = v.array() != nullptr && std::ranges::none_of(*v.array(), [](const json::Value &e) {
		return e.object() != nullptr || e.array() != nullptr;
	});
	if (n == 0 || plain) {
		std::string one = json::dump(v);
		if (n == 0 || one.size() <= 100) {
			out.push_back(pad + lead + one + tail);
			return;
		}
	}
	bool object = v.object() != nullptr;
	out.push_back(pad + lead + (object ? "{" : "["));
	size_t i = 0;
	if (object)
		for (const auto &[k, e] : *v.object())
			json_lines_of(e, depth + 1, json::dump(json::Value(k)) + ": ", ++i < n ? "," : "", out);
	else
		for (const json::Value &e : *v.array())
			json_lines_of(e, depth + 1, "", ++i < n ? "," : "", out);
	out.push_back(pad + (object ? "}" : "]") + tail);
}

}  // namespace

std::vector<std::string> json_lines(const json::Value &v) {
	std::vector<std::string> out;
	json_lines_of(v, 0, "", "", out);
	return out;
}

const char *Approvals::name(State s) {
	switch (s) {
	case State::Approved: return "approved";
	case State::Refused: return "refused";
	case State::Pending: return "pending";
	}
	return "pending";
}

}  // namespace wb::agent
