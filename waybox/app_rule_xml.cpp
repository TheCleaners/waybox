#include "waybox/parse.hpp"
#include "waybox/xml_ptr.hpp"
#include "waybox/numbers.hpp"
#include "waybox/app_rule_xml.hpp"

#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <algorithm>

namespace wb {

namespace {

/* (rc.xml's yes/no: wb::parse; nothing when there's no text) */
std::optional<bool> parse_bool(const std::optional<std::string> &s) {
	return s ? wb::parse<bool>(*s) : std::nullopt;
}

using xml::child;
using xml::is_element;
using xml::xc;

/* Its text, trimmed; nullopt with no such element. */
std::optional<std::string> text_of(xmlNode *parent, const char *name) {
	xmlNode *c = child(parent, name);
	if (c == nullptr)
		return std::nullopt;
	std::string s = xml::text(c).value_or("");
	size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
	return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

/* A plain number ("40"): from the area's start. ("-12" is Openbox's
 * from the far edge: a spec, resolve_position's.) */
bool plain_int(const std::string &s) {
	return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos;
}

/* Waybox's own settings in a rule (all else is kept as written). */
const char *const kRead[] = {"maximized", "fullscreen", "iconic", "focus", "decor", "layer",
		"desktop", "position", "size", "private"};

bool read_here(std::string_view name) {
	return std::ranges::any_of(kRead, [name](const char *k) { return name == k; });
}

/* A new element at the end of `parent`, on its own line, indented one
 * level past it (and the closing tag on its own line after it). */
xmlNode *add_child(xmlNode *parent, const char *name) {
	xmlNode *node = xmlNewNode(parent->ns, xc(name));
	int depth = 0;
	for (xmlNode *p = parent; p != nullptr && p->parent != nullptr; p = p->parent)
		++depth;
	std::string indent = "\n" + std::string(static_cast<size_t>(depth) * 2, ' ');
	xmlNode *last = parent->last;
	if (last != nullptr && xmlIsBlankNode(last)) {
		xmlAddPrevSibling(last, xmlNewText(xc(indent.c_str())));
		xmlAddPrevSibling(last, node);
	} else {
		xmlAddChild(parent, xmlNewText(xc(indent.c_str())));
		xmlAddChild(parent, node);
		std::string close = "\n" + std::string(static_cast<size_t>(depth > 0 ? depth - 1 : 0) * 2, ' ');
		xmlAddChild(parent, xmlNewText(xc(close.c_str())));
	}
	return node;
}

/* Removed, with the whitespace that indented it. */
void drop(xmlNode *c) {
	xmlNode *prev = c->prev;
	if (prev != nullptr && xmlIsBlankNode(prev)) {
		xmlUnlinkNode(prev);
		xmlFreeNode(prev);
	}
	xmlUnlinkNode(c);
	xmlFreeNode(c);
}

/* The element `name` with `text`, made or replaced in place (its
 * position kept); removed with nullopt. */
void set_text(xmlNode *parent, const char *name, const std::optional<std::string> &text) {
	xmlNode *c = child(parent, name);
	if (!text) {
		if (c != nullptr)
			drop(c);
		return;
	}
	if (c == nullptr)
		c = add_child(parent, name);
	xmlNodeSetContent(c, nullptr);
	xmlNodeAddContent(c, xc(text->c_str()));
}

std::optional<std::string> yes_no(const std::optional<bool> &b) {
	if (!b)
		return std::nullopt;
	return std::string(*b ? "yes" : "no");
}

std::optional<std::string> number(const std::optional<int> &n) {
	if (!n)
		return std::nullopt;
	return std::to_string(*n);
}

bool has_element_children(xmlNode *n) {
	for (xmlNode *c = n->children; c != nullptr; c = c->next)
		if (c->type == XML_ELEMENT_NODE)
			return true;
	return false;
}

void remove_if_empty(xmlNode *parent, const char *name) {
	xmlNode *c = child(parent, name);
	if (c != nullptr && !has_element_children(c))
		drop(c);
}

}  // namespace

AppRuleXml read_app_rule(xmlNode *app) {
	AppRuleXml out;
	AppRule &r = out.rule;
	r.class_pattern = xml::attr(app, "class").value_or("");
	r.name_pattern = xml::attr(app, "name").value_or("");
	r.title_pattern = xml::attr(app, "title").value_or("");
	r.tag_pattern = xml::attr(app, "tag").value_or("");
	/* Waybox's opt-in: the patterns as regular expressions. */
	if (std::string m = xml::attr(app, "match").value_or(""); m == "regex")
		r.patterns = AppRule::Patterns::Regex;
	else if (m == "iregex")
		r.patterns = AppRule::Patterns::IRegex;
	for (xmlAttr *a = app->properties; a != nullptr; a = a->next) {
		std::string_view n = reinterpret_cast<const char *>(a->name);
		if (n != "class" && n != "name" && n != "title" && n != "tag" && n != "match")
			out.kept.emplace_back(n);  /* role, type, groupname... */
	}
	r.maximized = parse_bool(text_of(app, "maximized"));
	r.fullscreen = parse_bool(text_of(app, "fullscreen"));
	r.iconic = parse_bool(text_of(app, "iconic"));
	r.focus = parse_bool(text_of(app, "focus"));
	r.keep_private = parse_bool(text_of(app, "private"));
	r.decor = parse_bool(text_of(app, "decor"));
	if (auto l = text_of(app, "layer")) {
		if (*l == "above" || *l == "top")
			r.layer = 1;
		else if (*l == "below" || *l == "bottom")
			r.layer = -1;
		else if (*l == "normal")
			r.layer = 0;
	}
	/* <desktop>N</desktop> (1-based) or "all"; anything else (Openbox's
	 * "current") leaves the default. */
	if (auto d = text_of(app, "desktop")) {
		if (*d == "all")
			r.desktop = AppRule::kAllDesktops;
		else if (auto n = wb::leading_number<int>(*d); n && *n >= 1)
			r.desktop = DesktopIndex::from_number(*n);
	}
	if (xmlNode *pos = child(app, "position")) {
		/* A plain number, or Openbox's other forms ("center", "50%",
		 * "-10"); force= means nothing here (Waybox always places it). */
		bool read = true;
		auto coord = [&](const char *name, std::optional<int> &n, std::string &spec) {
			auto t = text_of(pos, name);
			if (!t)
				return;
			if (auto v = plain_int(*t) ? wb::parse_number<int>(*t) : std::nullopt)
				n = *v;
			else if (position_spec_ok(*t))
				spec = *t;
			else
				read = false;
		};
		coord("x", r.x, r.x_spec);
		coord("y", r.y, r.y_spec);
		if (auto m = text_of(pos, "monitor"))
			r.monitor = *m;
		for (xmlNode *c = pos->children; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE && !is_element(c, "x") && !is_element(c, "y") &&
					!is_element(c, "monitor"))
				read = false;
		out.position_kept = !read;
	}
	if (xmlNode *size = child(app, "size")) {
		/* A size below 1 means nothing: ignored. */
		auto at_least_1 = [&](const char *name) -> std::optional<int> {
			auto t = text_of(size, name);
			auto v = t ? wb::leading_number<int>(*t) : std::nullopt;
			return v && *v >= 1 ? v : std::nullopt;
		};
		if (auto w = at_least_1("width"))
			r.width = *w;
		if (auto h = at_least_1("height"))
			r.height = *h;
	}
	for (xmlNode *c = app->children; c != nullptr; c = c->next)
		if (c->type == XML_ELEMENT_NODE && !read_here(reinterpret_cast<const char *>(c->name)))
			out.kept.emplace_back(reinterpret_cast<const char *>(c->name));
	return out;
}

void write_app_rule(xmlNode *app, const AppRule &r, bool position_kept) {
	auto set_attr = [app](const char *name, const std::string &v) {
		if (v.empty())
			xmlUnsetProp(app, xc(name));
		else
			xmlSetProp(app, xc(name), xc(v.c_str()));
	};
	set_attr("class", r.class_pattern);
	set_attr("name", r.name_pattern);
	set_attr("title", r.title_pattern);
	set_attr("tag", r.tag_pattern);
	set_attr("match", r.patterns == AppRule::Patterns::Regex ? "regex"
			: r.patterns == AppRule::Patterns::IRegex ? "iregex" : "");
	set_text(app, "desktop", r.desktop ? std::optional<std::string>(
			*r.desktop == AppRule::kAllDesktops ? "all" : std::to_string(r.desktop->number()))
			: std::nullopt);
	set_text(app, "layer", r.layer ? std::optional<std::string>(
			*r.layer > 0 ? "above" : *r.layer < 0 ? "below" : "normal") : std::nullopt);
	set_text(app, "decor", yes_no(r.decor));
	set_text(app, "focus", yes_no(r.focus));
	set_text(app, "maximized", yes_no(r.maximized));
	set_text(app, "fullscreen", yes_no(r.fullscreen));
	set_text(app, "iconic", yes_no(r.iconic));
	set_text(app, "private", yes_no(r.keep_private));
	if (!position_kept) {
		auto coord = [](const std::optional<int> &n, const std::string &spec) {
			return n ? number(n) : spec.empty() ? std::nullopt : std::optional<std::string>(spec);
		};
		if (r.x || r.y || !r.x_spec.empty() || !r.y_spec.empty() || !r.monitor.empty()) {
			xmlNode *pos = child(app, "position");
			if (pos == nullptr)
				pos = add_child(app, "position");
			set_text(pos, "x", coord(r.x, r.x_spec));
			set_text(pos, "y", coord(r.y, r.y_spec));
			set_text(pos, "monitor", r.monitor.empty() ? std::nullopt
					: std::optional<std::string>(r.monitor));
		} else {
			set_text(app, "position", std::nullopt);
		}
	}
	if (r.width || r.height) {
		xmlNode *size = child(app, "size");
		if (size == nullptr)
			size = add_child(app, "size");
		set_text(size, "width", number(r.width));
		set_text(size, "height", number(r.height));
		remove_if_empty(app, "size");
	} else {
		set_text(app, "size", std::nullopt);
	}
}

}  // namespace wb
