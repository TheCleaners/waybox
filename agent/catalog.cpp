/*
 * What the hub offers agents (catalog.hpp).
 */
#include "catalog.hpp"

#include <algorithm>
#include <cstdlib>
#include <set>

#include "waybox/ini_doc.hpp"

namespace wb::agent {

namespace {

const std::set<std::string> kSensitivities = {"read", "content", "act", "destroy", "exec",
		"capture", "input", "ui"};

/* Lowercase [a-z0-9_-], other characters as `_`, `__` collapsed. */
std::string clean(const std::string &s) {
	std::string out;
	for (char ch : s) {
		char c = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
			c = '_';
		if (c == '_' && !out.empty() && out.back() == '_')
			continue;
		out += c;
	}
	return out;
}

bool yes(const std::string &v, bool fallback) {
	if (v == "yes" || v == "true")
		return true;
	if (v == "no" || v == "false")
		return false;
	return fallback;
}

}  // namespace

std::string Localized::for_(const std::vector<std::string> &languages) const {
	for (const std::string &l : languages)
		if (auto it = by_language.find(l); it != by_language.end() && !l.empty())
			return it->second;
	return untranslated();
}

std::string Localized::untranslated() const {
	auto it = by_language.find("");
	return it != by_language.end() ? it->second : "";
}

namespace {

/* Key= and Key[xx]= of a section, into `out`. */
void read_localized(const ini::Document &doc, const std::string &section, std::string_view key,
		Localized &out) {
	for (const auto &[k, v] : doc.entries(section)) {
		if (k == key)
			out.by_language[""] = v;
		else if (k.size() > key.size() + 2 && k.starts_with(key) && k[key.size()] == '[' && k.ends_with("]"))
			out.by_language[k.substr(key.size() + 1, k.size() - key.size() - 2)] = v;
	}
}

}  // namespace

std::string ManifestTool::title_for(const std::vector<std::string> &languages) const {
	for (const std::string &l : languages)
		if (auto it = titles.find(l); it != titles.end() && !l.empty())
			return it->second;
	auto it = titles.find("");
	return it != titles.end() ? it->second : "";
}

Manifest read_manifest(std::string_view ini_text) {
	Manifest m;
	auto doc = ini::Document::parse(ini_text);
	m.id = doc.get("Provider", "Id").value_or("");
	m.name = doc.get("Provider", "Name").value_or(m.id);
	m.mode = doc.get("Provider", "Mode").value_or("activated");
	m.exec = doc.get("Provider", "Exec").value_or("");
	m.script = doc.get("Provider", "Script").value_or("");
	for (const auto &[k, v] : doc.entries("Loads"))
		if (size_t sp = v.find(' '); k.starts_with("File") && sp != std::string::npos && sp + 1 < v.size())
			m.loads.push_back(v.substr(sp + 1));
	m.description = doc.get("Provider", "Description").value_or("");
	m.icon = doc.get("Provider", "Icon").value_or("");
	read_localized(doc, "Provider", "Name", m.names);
	read_localized(doc, "Provider", "Description", m.descriptions);
	std::string version = doc.get("Provider", "Version").value_or("1");
	if (m.id.empty()) {
		m.error = "no [Provider] Id";
		return m;
	}
	if (version != "1") {
		m.error = "manifest version " + version + " (this hub reads 1)";
		return m;
	}
	if (m.mode != "activated" && m.mode != "registers" && m.mode != "compositor" && m.mode != "hosted") {
		m.error = "Mode=" + m.mode + ": activated, registers, compositor or hosted";
		return m;
	}

	for (const std::string &section : doc.sections()) {
		if (!section.starts_with("Tool "))
			continue;
		std::string name = section.substr(5);
		ManifestTool t;
		t.sensitivity = doc.get(section, "Sensitivity").value_or("");
		t.description = doc.get(section, "Description").value_or("");
		read_localized(doc, section, "Description", t.descriptions);
		for (const auto &[k, v] : doc.entries(section)) {
			if (k == "Title")
				t.titles[""] = v;
			else if (k.starts_with("Title[") && k.ends_with("]") && k.size() > 7)
				t.titles[k.substr(6, k.size() - 7)] = v;
		}
		t.untrusted = yes(doc.get(section, "Untrusted").value_or(""), true);
		t.reach = doc.get(section, "Reach").value_or("local");
		t.once_only = doc.get(section, "OnceOnly").value_or("");
		if (auto r = doc.get(section, "Replaces")) {
			size_t sp = r->find(' ');
			std::string arg = r->substr(0, sp), path = sp == std::string::npos ? "" : r->substr(sp + 1);
			bool under_home = false;
			for (const char *start : {"~/", "$HOME/", "$XDG_CONFIG_HOME/", "$XDG_DATA_HOME/", "$XDG_STATE_HOME/"})
				under_home = under_home || (path.starts_with(start) && path.size() > std::string_view(start).size());
			if (arg.empty() || !under_home || path.find("/../") != std::string::npos || path.ends_with("/.."))
				m.error = "[" + section + "] Replaces=" + *r + ": an argument's name and the user's "
						"file it replaces (~/…, $XDG_CONFIG_HOME/…, $XDG_DATA_HOME/…, $XDG_STATE_HOME/…)";
			t.replaces_arg = arg;
			t.replaces_path = path;
		}
		std::string secret = doc.get(section, "Secret").value_or("");
		for (size_t at = 0; at <= secret.size();) {
			size_t comma = secret.find(',', at);
			std::string one = secret.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
			while (!one.empty() && one.front() == ' ')
				one.erase(0, 1);
			while (!one.empty() && one.back() == ' ')
				one.pop_back();
			if (!one.empty())
				t.secret.push_back(one);
			if (comma == std::string::npos)
				break;
			at = comma + 1;
		}
		m.tools[name] = t;
	}
	if (auto kinds = doc.get("UI", "Kinds")) {
		for (size_t at = 0; at <= kinds->size();) {
			size_t comma = kinds->find(',', at);
			std::string one = kinds->substr(at, comma == std::string::npos ? std::string::npos : comma - at);
			std::erase(one, ' ');
			if (!one.empty() && std::ranges::find(m.ui_kinds, one) == m.ui_kinds.end()) {
				if (!ui_kind(one)) {
					m.error = "[UI] Kinds: " + one + " isn't a kind a UI provider renders "
							"(ask, choose, form, output, progress)";
					return m;
				}
				m.ui_kinds.push_back(one);
			}
			if (comma == std::string::npos)
				break;
			at = comma + 1;
		}
		if (m.ui_kinds.empty())
			m.error = "[UI] Kinds: none";
		else if (m.mode != "registers")
			m.error = "[UI]: a UI provider registers (Mode=registers)";
		else if (!m.tools.empty())
			m.error = "[UI]: a UI provider offers no tools (its tools: a manifest of their own)";
	}
	return m;
}

std::string replaces_file(const ManifestTool &t) {
	if (t.replaces_path.empty())
		return {};
	const char *home = getenv("HOME");
	auto folder = [&](const char *var, const char *under_home) -> std::string {
		if (const char *v = getenv(var); v != nullptr && v[0] == '/')
			return v;
		return home != nullptr && home[0] == '/' ? std::string(home) + under_home : std::string();
	};
	const std::string &p = t.replaces_path;
	std::string base;
	size_t rest = 0;
	if (p.starts_with("~/") || p.starts_with("$HOME/")) {
		base = home != nullptr && home[0] == '/' ? home : "";
		rest = p.find('/');
	} else if (p.starts_with("$XDG_CONFIG_HOME/")) {
		base = folder("XDG_CONFIG_HOME", "/.config");
		rest = p.find('/');
	} else if (p.starts_with("$XDG_DATA_HOME/")) {
		base = folder("XDG_DATA_HOME", "/.local/share");
		rest = p.find('/');
	} else if (p.starts_with("$XDG_STATE_HOME/")) {
		base = folder("XDG_STATE_HOME", "/.local/state");
		rest = p.find('/');
	}
	return base.empty() ? std::string() : base + p.substr(rest);
}

bool ui_kind(std::string_view kind) {
	return kind == "ask" || kind == "choose" || kind == "form" || kind == "output" || kind == "progress";
}

std::string short_name(const std::string &id) {
	size_t dot = id.rfind('.');
	std::string s = clean(dot == std::string::npos ? id : id.substr(dot + 1));
	if (s.size() > 16)
		s.resize(16);
	return s;
}

std::string offered_name(const std::string &short_name, const std::string &tool) {
	std::string name = short_name + "__" + clean(tool);
	return name.size() <= 48 ? name : std::string();
}

bool reserved_short_name(const std::string &shrt, bool compositor) {
	if (shrt == "desktop" || shrt == "ui" || shrt == "tools")  /* (the hub's own; tools: the gateway's) */
		return true;
	return shrt == "waybox" && !compositor;
}

namespace {

/* The hints a manifest implies, from the sensitivity and reach. */
struct Implied {
	bool known, reads, destroys, outside;
};
Implied implied(const ManifestTool &t) {
	const std::string &s = t.sensitivity;
	return {kSensitivities.contains(s), s == "read" || s == "content" || s == "capture",
			s == "destroy" || s == "exec" || s == "input",
			t.reach == "outside" || s == "exec" || s == "input"};
}

/* A tool's annotations that contradict its manifest: its MCP hints say
 * otherwise than the sensitivity and reach imply. */
bool contradicts(const json::Value &def, const Implied &i) {
	const json::Value *a = def.get("annotations");
	if (a == nullptr)
		return false;
	auto hint = [&](const char *k) -> const bool * {
		const json::Value *v = a->get(k);
		return v != nullptr ? v->boolean() : nullptr;
	};
	const bool *ro = hint("readOnlyHint");
	const bool *ds = hint("destructiveHint");
	const bool *ow = hint("openWorldHint");
	return (ro && i.known && *ro != i.reads) || (ds && i.known && *ds != i.destroys) ||
			(ow && *ow && !i.outside);
}

const json::Value *named_in(const json::Array &defs, const std::string &tool) {
	for (const json::Value &d : defs)
		if (d.str("name") == tool)
			return &d;
	return nullptr;
}

}  // namespace

json::Object given_definition(const std::string &name, const ManifestTool &t, const json::Value &def) {
	/* (all three hints: MCP's defaults would otherwise apply) */
	Implied i = implied(t);
	const json::Value *in = def.get("inputSchema"), *out = def.get("outputSchema");
	json::Object o{
		{"name", name},
		{"description", t.description},
		{"inputSchema", in != nullptr ? *in : json::Value(json::Object{{"type", "object"}})},
		{"annotations", json::Object{{"readOnlyHint", i.known ? i.reads : false},
				{"destructiveHint", i.known ? i.destroys : true},
				{"openWorldHint", i.outside}}},
	};
	if (out != nullptr)
		o["outputSchema"] = *out;
	/* (agents get the untranslated title, as the description: it doesn't
	 * change with the locale) */
	if (std::string title = t.title_for({}); !title.empty())
		o["title"] = title;
	return o;
}

std::vector<OfferedTool> merge_tools(const Manifest &m, const json::Array &live,
		const json::Array *approved, std::vector<std::string> &notes, bool compositor) {
	std::vector<OfferedTool> out;
	std::string shrt = short_name(m.id);
	if (reserved_short_name(shrt, compositor)) {
		notes.push_back(m.id + ": its short name (" + shrt + ") is reserved: refused");
		return out;
	}
	if (approved == nullptr && !compositor) {
		notes.push_back(m.id + ": its tools' definitions aren't approved: none offered");
		return out;
	}
	for (const json::Value &def : live) {
		std::string tool = def.str("name");
		auto it = m.tools.find(tool);
		if (it == m.tools.end()) {
			notes.push_back(tool + ": not in the manifest: refused");
			continue;
		}
		/* What agents get of it: its definition as approved (pinned), the
		 * live one only where there's none (the compositor's). */
		const json::Value *pinned = approved != nullptr ? named_in(*approved, tool) : &def;
		if (pinned == nullptr) {
			notes.push_back(tool + ": not among the tools the user approved: refused");
			continue;
		}
		const ManifestTool &mt = it->second;
		/* Its own hints may not contradict the manifest. */
		if (contradicts(def, implied(mt)) || contradicts(*pinned, implied(mt))) {
			notes.push_back(tool + ": its hints contradict its manifest: refused");
			continue;
		}
		std::string name = offered_name(shrt, tool);
		if (name.empty()) {
			notes.push_back(tool + ": its name is too long to offer: refused");
			continue;
		}
		/* What it says live and the approval doesn't: ignored, logged (the
		 * compositor's descriptions are its own shorter ones: not logged). */
		if (pinned != &def) {
			for (const char *k : {"inputSchema", "outputSchema"}) {
				const json::Value *now = def.get(k), *then = pinned->get(k);
				if ((now == nullptr) != (then == nullptr) || (now != nullptr && !(*now == *then)))
					notes.push_back(tool + ": its live " + k + " differs from the approved one: ignored");
			}
			if (const json::Value *d = def.get("description"); d != nullptr && !(*d == json::Value(mt.description)))
				notes.push_back(tool + ": its live description differs from the approved one: ignored");
		}
		OfferedTool t;
		t.provider = m.id;
		t.provider_name = m.name;
		t.tool = tool;
		t.name = name;
		t.manifest = mt;
		t.compositor = compositor;
		t.definition = given_definition(name, mt, *pinned);
		out.push_back(std::move(t));
	}
	return out;
}

Level preset_level(const std::string &preset, const OfferedTool &t) {
	const std::string &s = t.manifest.sensitivity;
	if (!kSensitivities.contains(s))
		return Level::Off;  /* unknown: the most guarded */
	if (preset == "full")
		return Level::Allow;
	if (preset == "trusted") {
		if (s == "read" || s == "content" || s == "act" || s == "ui")
			return Level::Allow;
		if (s == "destroy" || s == "exec" || s == "capture")
			return Level::Ask;
		return Level::Off;
	}
	/* safe (and anything else: the default) */
	if (s == "read")
		return Level::Allow;
	if (s == "content")
		return t.compositor && t.tool == "window_titles" ? Level::Allow : Level::Off;
	if (s == "ui")
		return Level::Ask;
	return Level::Off;
}

}  // namespace wb::agent
