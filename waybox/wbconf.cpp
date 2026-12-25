/*
 * rc.xml model for wbconf: a thin libxml2 wrapper that reads and writes only
 * the settings wbconf manages, preserving the rest of the user's configuration
 * (keybindings, application rules) and its comments. The GTK UI binds to the
 * plain WayboxSettings struct; this file is the XML glue and is unit-tested via
 * in-memory round-trips (test/wbconf_test.cpp).
 */
#include "waybox/parse.hpp"
#include "waybox/numbers.hpp"
#include "waybox/atomic_file.hpp"
#include "waybox/xml_edit.hpp"
#include "waybox/app_rule_xml.hpp"
#include "waybox/font_spec.hpp"
#include "waybox/wbconf.hpp"
#include "waybox/startup.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cerrno>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libxml/parser.h>
#include <libxml/xmlversion.h>
#include <libxml/tree.h>
#include "waybox/find_ptr.hpp"

#include "waybox/theme.hpp"
#include "waybox/xml_strict.hpp"
#include "waybox/contains.hpp"

namespace wb {

namespace {

using xml::is_element;
using xml::xc;

/* Append a new element child `name` to `parent`, inheriting the document's
 * default namespace so it serialises like the hand-written nodes. A little
 * leading whitespace keeps the output readable. */
xmlNode *new_child(xmlNode *parent, const char *name) {
	xmlNodePtr node = xmlNewNode(parent->ns, xc(name));
	if (node == nullptr)
		return nullptr;
	/* Indent the new node one level past its parent for legibility. */
	int depth = 0;
	for (xmlNode *p = parent; p != nullptr && p->parent != nullptr; p = p->parent)
		++depth;
	std::string indent = "\n" + std::string(static_cast<size_t>(depth) * 2, ' ');
	/* Before the whitespace that indents the parent's closing tag, so the
	 * new element gets its own line above it. */
	xmlNode *last = parent->last;
	if (last != nullptr && xmlIsBlankNode(last)) {
		xmlAddPrevSibling(last, xmlNewText(xc(indent.c_str())));
		xmlAddPrevSibling(last, node);
	} else {
		xmlAddChild(parent, xmlNewText(xc(indent.c_str())));
		xmlAddChild(parent, node);
	}
	return node;
}

/* Find or create the element child `name` under `parent`. */
xmlNode *ensure_child(xmlNode *parent, const char *name) {
	if (xmlNode *existing = xml::child(parent, name))
		return existing;
	return new_child(parent, name);
}

/* Walk/create a path of nested element names from the root, returning the leaf. */
xmlNode *ensure_path(xmlNode *root, const std::vector<const char *> &path) {
	xmlNode *node = root;
	for (const char *name : path) {
		node = ensure_child(node, name);
		if (node == nullptr)
			return nullptr;
	}
	return node;
}

/* Resolve an existing path of nested elements, or nullptr if any is missing. */
xmlNode *find_path(xmlNode *root, const std::vector<const char *> &path) {
	xmlNode *node = root;
	for (const char *name : path) {
		node = xml::child(node, name);
		if (node == nullptr)
			return nullptr;
	}
	return node;
}

std::string trimmed(const std::string &s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos)
		return {};
	return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

bool is_match_key(const std::string &key) {
	return key == "name" || key == "make" || key == "model" || key == "serial";
}

OutputMatch output_match_of(xmlNode *o) {
	return {xml::attr(o, "name").value_or(""), xml::attr(o, "make").value_or(""),
			xml::attr(o, "model").value_or(""), xml::attr(o, "serial").value_or("")};
}

std::optional<int> to_int(const std::optional<std::string> &s) {
	return s ? wb::parse_number<int>(*s) : std::nullopt;  /* (not "12abc", not "1.5") */
}

std::optional<bool> to_bool(const std::optional<std::string> &s) {
	return s ? wb::parse<bool>(*s) : std::nullopt;  /* (as Waybox reads it) */
}

const char *bool_str(bool b) { return b ? "yes" : "no"; }

/* Other names the compositor accepts for a font place (case-insensitively):
 * Openbox has active and inactive OSD fonts, waybox one. */
std::vector<std::string> place_aliases(const char *place) {
	if (std::strcmp(place, "ActiveOnScreenDisplay") == 0)
		return {"activeonscreendisplay", "inactiveonscreendisplay", "onscreendisplay"};
	std::string lower = place;
	std::transform(lower.begin(), lower.end(), lower.begin(),
			[](unsigned char c) { return std::tolower(c); });
	return {lower};
}

/* The <theme><font place="P"> element, or nullptr. */
xmlNode *find_font(xmlNode *root, const char *place) {
	xmlNode *theme = xml::child(root, "theme");
	if (theme == nullptr)
		return nullptr;
	std::vector<std::string> names = place_aliases(place);
	for (const std::string &name : names) {
		for (xmlNode *c = theme->children; c != nullptr; c = c->next) {
			if (!is_element(c, "font"))
				continue;
			auto p = xml::attr(c, "place");
			if (!p)
				continue;
			std::transform(p->begin(), p->end(), p->begin(),
					[](unsigned char ch) { return std::tolower(ch); });
			if (*p == name)
				return c;
		}
	}
	return nullptr;
}

/* Compose a <font place="P"> into a Pango-style string, "Inter Semi-Bold
 * Italic Condensed 11" (wb::font::to_pango), or nullopt if it's absent. */
std::optional<std::string> read_font(xmlNode *root, const char *place) {
	xmlNode *font = find_font(root, place);
	if (font == nullptr)
		return std::nullopt;
	wb::font::Styled st;
	st.family = xml::text(xml::child(font, "name")).value_or("Sans");
	if (auto size = xml::text(xml::child(font, "size")); size && !size->empty())
		st.size = std::atof(size->c_str());
	if (auto w = xml::text(xml::child(font, "weight")))
		if (int v = wb::font::weight_named(*w); v > 0)
			st.weight = v;
	if (auto sl = xml::text(xml::child(font, "slant"))) {
		std::string l = *sl;
		std::transform(l.begin(), l.end(), l.begin(),
				[](unsigned char c) { return std::tolower(c); });
		st.italic = l == "italic" || l == "oblique";
	}
	if (auto wd = xml::text(xml::child(font, "width")))
		if (int v = wb::font::width_named(*wd); v > 0)
			st.width = v;
	return wb::font::to_pango(st);
}

}  // namespace

void RcDocument::DocFree::operator()(_xmlDoc *d) const {
	xmlFreeDoc(d);
}

RcDocument::RcDocument(RcDocument &&) noexcept = default;
RcDocument &RcDocument::operator=(RcDocument &&) noexcept = default;
RcDocument::~RcDocument() = default;

namespace {

std::optional<xmlDocPtr> parse_strict(const char *data, int size, const char *path,
		LoadError *error) {
	XmlError err;
	xmlDocPtr doc = read_xml_strict(path, &err, data, size);
	if (doc == nullptr) {
		if (error != nullptr)
			*error = LoadError{err.message, err.line};
		return std::nullopt;
	}
	return doc;
}

}  // namespace

std::optional<RcDocument> RcDocument::load_file(const std::string &path,
		LoadError *error) {
	std::ifstream in(path, std::ios::binary);
	std::stringstream text;
	text << in.rdbuf();
	std::string xml = text.str();
	/* (Not read here: libxml2 says why.) */
	auto doc = in && !xml.empty()
			? parse_strict(xml.data(), static_cast<int>(xml.size()), path.c_str(), error)
			: parse_strict(nullptr, 0, path.c_str(), error);
	if (!doc)
		return std::nullopt;
	RcDocument rc(*doc);
	rc.keep_style(xml);
	return rc;
}

std::optional<RcDocument> RcDocument::from_string(const std::string &xml,
		LoadError *error) {
	auto doc = parse_strict(xml.c_str(), static_cast<int>(xml.size()), "rc.xml", error);
	if (!doc)
		return std::nullopt;
	RcDocument rc(*doc);
	rc.keep_style(xml);
	return rc;
}

void RcDocument::keep_style(const std::string &text) {
	xml_edit::TextStyle style = xml_edit::text_style(text);
	prolog_ = style.prolog;
	crlf_ = style.crlf;
}

bool output_rule_matches(const OutputMatch &rule, const OutputMatch &monitor) {
	if (rule.empty())
		return false;
	return (rule.name.empty() || rule.name == monitor.name) &&
			(rule.make.empty() || rule.make == monitor.make) &&
			(rule.model.empty() || rule.model == monitor.model) &&
			(rule.serial.empty() || rule.serial == monitor.serial);
}

int applying_output_rule(const std::vector<OutputSetting> &rules, const OutputMatch &monitor) {
	for (size_t i = 0; i < rules.size(); ++i)
		if (output_rule_matches(rules[i].match(), monitor))
			return static_cast<int>(i);
	return -1;
}

WayboxSettings RcDocument::read() const {
	WayboxSettings s;
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr)
		return s;

	s.theme_name = xml::text(find_path(root, {"theme", "name"}));
	s.placement_policy = xml::text(find_path(root, {"placement", "policy"}));
	s.margin_top = to_int(xml::text(find_path(root, {"margins", "top"})));
	s.margin_bottom = to_int(xml::text(find_path(root, {"margins", "bottom"})));
	s.margin_left = to_int(xml::text(find_path(root, {"margins", "left"})));
	s.margin_right = to_int(xml::text(find_path(root, {"margins", "right"})));

	xmlNode *menu = find_path(root, {"waybox", "menu"});
	s.menu_source = xml::attr(menu, "source");
	s.menu_submenu_open = xml::attr(menu, "submenuOpen");
	s.menu_hover_delay = to_int(xml::attr(menu, "hoverDelay"));
	s.menu_wrap = to_bool(xml::attr(menu, "wrap"));
	s.menu_icons = to_bool(xml::attr(menu, "icons"));

	xmlNode *sw = find_path(root, {"waybox", "switcher"});
	s.switcher_order = xml::attr(sw, "order");
	s.switcher_osd = to_bool(xml::attr(sw, "osd"));
	s.switcher_wrap = to_bool(xml::attr(sw, "wrap"));
	s.switcher_icons = to_bool(xml::attr(sw, "icons"));

	xmlNode *tb = find_path(root, {"waybox", "titlebar"});
	s.titlebar_pad_y = to_int(xml::attr(tb, "paddingY"));
	s.titlebar_button_size = to_int(xml::attr(tb, "buttonSize"));
	s.titlebar_resize_grab = to_int(xml::attr(tb, "resizeGrab"));
	s.title_layout = xml::text(find_path(root, {"theme", "titleLayout"}));
	s.icon_theme = xml::text(find_path(root, {"theme", "icons"}));

	s.font_active_window = read_font(root, "ActiveWindow");
	s.font_inactive_window = read_font(root, "InactiveWindow");
	s.font_menu_header = read_font(root, "MenuHeader");
	s.font_menu_item = read_font(root, "MenuItem");
	s.font_osd = read_font(root, "ActiveOnScreenDisplay");

	s.desktops_number = to_int(xml::text(find_path(root, {"desktops", "number"})));
	if (xmlNode *names = find_path(root, {"desktops", "names"})) {
		std::vector<std::string> list;
		for (xmlNode *c = names->children; c != nullptr; c = c->next)
			if (is_element(c, "name"))
				list.push_back(xml::text(c).value_or(""));
		s.desktop_names = list;
	}
	s.desktop_popup_time = to_int(xml::text(find_path(root, {"desktops", "popupTime"})));

	xmlNode *et = find_path(root, {"waybox", "edgeTiling"});
	s.edge_tiling = to_bool(xml::attr(et, "enabled"));
	s.edge_tiling_range = to_int(xml::attr(et, "range"));

	if (xmlNode *outs = find_path(root, {"waybox", "outputs"})) {
		for (xmlNode *o = outs->children; o != nullptr; o = o->next) {
			if (!is_element(o, "output"))
				continue;
			OutputSetting out;
			OutputMatch m = output_match_of(o);
			if (m.empty())
				continue;  /* matches nothing */
			bool seen = false;
			for (const OutputSetting &e : s.outputs)
				seen = seen || e.from == m;
			if (seen)
				continue;  /* never applies: an earlier rule has its matcher */
			out.name = m.name;
			out.make = m.make;
			out.model = m.model;
			out.serial = m.serial;
			out.from = m;
			for (xmlAttr *a = o->properties; a != nullptr; a = a->next) {
				std::string key = reinterpret_cast<const char *>(a->name);
				if (!is_match_key(key))
					out.attrs[key] = xml::attr(o, key.c_str()).value_or("");
			}
			s.outputs.push_back(out);
		}
	}
	s.hdr_outputs = xml::attr(find_path(root, {"waybox", "hdr"}), "outputs");
	s.cursor_theme = xml::attr(find_path(root, {"waybox", "cursor"}), "theme");
	s.cursor_size = xml::attr(find_path(root, {"waybox", "cursor"}), "size");

	auto read_children = [](xmlNode *parent, std::map<std::string, std::string> &into) {
		for (xmlNode *c = parent ? parent->children : nullptr; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE)
				into[reinterpret_cast<const char *>(c->name)] = xml::text(c).value_or("");
	};
	read_children(find_path(root, {"keyboard", "xkb"}), s.xkb);
	read_children(find_path(root, {"mouse", "libinput"}), s.libinput);

	if (xmlNode *st = find_path(root, {"waybox", "startup"})) {
		for (xmlNode *c = st->children; c != nullptr; c = c->next) {
			if (!is_element(c, "program"))
				continue;
			StartupSetting p;
			p.command = trimmed(xml::text(c).value_or(""));
			for (xmlAttr *a = c->properties; a != nullptr; a = a->next) {
				std::string key = reinterpret_cast<const char *>(a->name);
				p.attrs[key] = xml::attr(c, key.c_str()).value_or("");
			}
			p.name = startup_name(p.attrs.count("name") ? p.attrs["name"] : "", p.command);
			s.startup.push_back(std::move(p));
		}
	}
	s.idle_screen_off = to_int(xml::attr(find_path(root, {"waybox", "idle"}), "screenOff"));
	if (xmlNode *im = find_path(root, {"waybox", "inputMethod"})) {
		InputMethodSetting ims;
		ims.command = xml::attr(im, "command").value_or("");
		for (xmlNode *c = im->children; c != nullptr; c = c->next)
			if (is_element(c, "env"))
				ims.env.emplace_back(xml::attr(c, "name").value_or(""),
						xml::attr(c, "value").value_or(""));
		s.input_method = ims;
	}

	s.xwayland = to_bool(xml::attr(find_path(root, {"waybox", "xwayland"}), "enabled"));
	s.virtual_input = xml::attr(find_path(root, {"waybox", "virtualInput"}), "allow");
	return s;
}

namespace {

/* Set or remove an element's text, creating the path on set. */
void put_text(xmlNode *root, const std::vector<const char *> &path,
		const std::optional<std::string> &value) {
	if (value) {
		xmlNode *node = ensure_path(root, path);
		if (node != nullptr) {
			/* AddContent escapes & and <; SetContent would read them as
			 * markup. */
			xmlNodeSetContent(node, nullptr);
			xmlNodeAddContent(node, xc(value->c_str()));
		}
	} else if (xmlNode *node = find_path(root, path)) {
		xmlUnlinkNode(node);
		xmlFreeNode(node);
	}
}

/* Set or remove an attribute on an element path, creating the path on set. */
void put_attr(xmlNode *root, const std::vector<const char *> &path,
		const char *attr, const std::optional<std::string> &value) {
	if (value) {
		xmlNode *node = ensure_path(root, path);
		if (node != nullptr)
			xmlSetProp(node, xc(attr), xc(value->c_str()));
	} else if (xmlNode *node = find_path(root, path)) {
		xmlUnsetProp(node, xc(attr));
	}
}

std::optional<std::string> int_str(const std::optional<int> &v) {
	if (!v)
		return std::nullopt;
	return std::to_string(*v);
}

std::optional<std::string> bool_opt_str(const std::optional<bool> &v) {
	if (!v)
		return std::nullopt;
	return std::string(bool_str(*v));
}

/* The <desktops><names> list: rewritten when it changes. */
void put_names(xmlNode *root, const std::optional<std::vector<std::string>> &names) {
	if (xmlNode *old = find_path(root, {"desktops", "names"})) {
		xmlUnlinkNode(old);
		xmlFreeNode(old);
	}
	if (!names || names->empty())
		return;
	xmlNode *list = ensure_path(root, {"desktops", "names"});
	for (const std::string &n : *names) {
		xmlNode *name = xmlNewNode(list->ns, xc("name"));
		xmlNodeAddContent(name, xc(n.c_str()));  /* (escapes; SetContent wouldn't) */
		xmlAddChild(list, name);
	}
}

/* The <waybox><startup><program> known as `name`, or nullptr. */
xmlNode *find_program(xmlNode *root, const std::string &name) {
	xmlNode *st = find_path(root, {"waybox", "startup"});
	for (xmlNode *c = st ? st->children : nullptr; c != nullptr; c = c->next) {
		if (!is_element(c, "program"))
			continue;
		auto n = xml::attr(c, "name");
		if (startup_name(n.value_or(""), trimmed(xml::text(c).value_or(""))) == name)
			return c;
	}
	return nullptr;
}

/* Remove an element and the whitespace that indented it. */
void unlink_element(xmlNode *node) {
	xmlNode *prev = node->prev;
	if (prev != nullptr && xmlIsBlankNode(prev)) {
		xmlUnlinkNode(prev);
		xmlFreeNode(prev);
	}
	xmlUnlinkNode(node);
	xmlFreeNode(node);
}

/* Write <startup> program by program: a program that didn't change keeps
 * its element (and comments around it) untouched. */
void put_startup(xmlNode *root, const std::vector<StartupSetting> &now,
		const std::vector<StartupSetting> *was) {
	for (const StartupSetting &p : now) {
		const StartupSetting *old = nullptr;
		if (was != nullptr)
			for (const StartupSetting &w : *was)
				if (w.name == p.name)
					old = &w;
		if (old != nullptr && *old == p)
			continue;
		xmlNode *node = find_program(root, old != nullptr ? old->name : p.name);
		if (node == nullptr)
			node = new_child(ensure_path(root, {"waybox", "startup"}), "program");
		if (node == nullptr)
			continue;
		xmlNodeSetContent(node, nullptr);
		xmlNodeAddContent(node, xc(p.command.c_str()));  /* escapes & < > */
		std::vector<std::string> drop;
		for (xmlAttr *a = node->properties; a != nullptr; a = a->next) {
			std::string key = reinterpret_cast<const char *>(a->name);
			if (!p.attrs.contains(key))
				drop.push_back(key);
		}
		for (const std::string &key : drop)
			xmlUnsetProp(node, xc(key.c_str()));
		for (const auto &[key, value] : p.attrs)
			xmlSetProp(node, xc(key.c_str()), xc(value.c_str()));
	}
	/* Programs no longer listed go. */
	if (was != nullptr)
		for (const StartupSetting &w : *was) {
			bool kept = false;
			for (const StartupSetting &p : now)
				kept = kept || p.name == w.name;
			if (!kept)
				if (xmlNode *node = find_program(root, w.name))
					unlink_element(node);
		}
	/* And an empty <startup> with them. */
	if (xmlNode *st = find_path(root, {"waybox", "startup"})) {
		bool empty = true;
		for (xmlNode *c = st->children; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE || c->type == XML_COMMENT_NODE)
				empty = false;
		if (empty)
			unlink_element(st);
	}
}

/* The first <waybox><outputs><output> with exactly matcher `m`, or
 * nullptr. */
xmlNode *find_output(xmlNode *root, const OutputMatch &m) {
	if (m.empty())
		return nullptr;
	xmlNode *outs = find_path(root, {"waybox", "outputs"});
	for (xmlNode *o = outs ? outs->children : nullptr; o != nullptr; o = o->next)
		if (is_element(o, "output") && output_match_of(o) == m)
			return o;
	return nullptr;
}

/* Write one rule: its matcher (rewritten where the rule is), and of its
 * attributes only those that differ from `base` (all of them without
 * one). A rule left with no settings is removed. */
void put_output(xmlNode *root, const OutputSetting &out, const OutputSetting *base) {
	xmlNode *node = find_output(root, out.from);
	std::map<std::string, std::string> before = base ? base->attrs
			: std::map<std::string, std::string>{};
	if (out.attrs.empty() || out.match().empty()) {
		if (node != nullptr) {
			xmlUnlinkNode(node);
			xmlFreeNode(node);
		}
		return;
	}
	if (node == nullptr) {
		xmlNode *outs = ensure_path(root, {"waybox", "outputs"});
		node = new_child(outs, "output");
		/* Before the rule it must win over (the first match applies). */
		if (xmlNode *ahead = find_output(root, out.before); ahead != nullptr && ahead != node) {
			xmlUnlinkNode(node);
			xmlAddPrevSibling(ahead, node);
		}
		before.clear();  /* every attribute written */
	}
	/* Last to first, each new one put first: name, make, model, serial
	 * lead, as written by hand; one already there stays where it is. */
	const std::pair<const char *, const std::string *> match[] = {
		{"serial", &out.serial}, {"model", &out.model}, {"make", &out.make},
		{"name", &out.name}};
	for (const auto &[key, value] : match) {
		if (value->empty()) {
			if (xmlHasProp(node, xc(key)))
				xmlUnsetProp(node, xc(key));
		} else if (xmlHasProp(node, xc(key))) {
			xmlSetProp(node, xc(key), xc(value->c_str()));
		} else if (xmlAttr *a = xmlNewProp(node, xc(key), xc(value->c_str()));
				a != nullptr && a != node->properties) {
			/* Appended: moved to the front. */
			if (a->prev != nullptr)
				a->prev->next = a->next;
			if (a->next != nullptr)
				a->next->prev = a->prev;
			a->prev = nullptr;
			a->next = node->properties;
			node->properties->prev = a;
			node->properties = a;
		}
	}
	for (const auto &[key, value] : out.attrs) {
		if (is_match_key(key))
			continue;
		if (!before.contains(key) || before.at(key) != value)
			xmlSetProp(node, xc(key.c_str()), xc(value.c_str()));
	}
	for (const auto &[key, value] : before)
		if (!out.attrs.contains(key) && !is_match_key(key))
			xmlUnsetProp(node, xc(key.c_str()));
}

/* Create/update or remove the <theme><font place="P"> element from a
 * Pango-style string (wb::font::from_pango). */
void put_font(xmlNode *root, const char *place,
		const std::optional<std::string> &value) {
	xmlNode *existing = find_font(root, place);
	if (!value) {
		if (existing) {
			xmlUnlinkNode(existing);
			xmlFreeNode(existing);
		}
		return;
	}
	wb::font::Styled st = wb::font::from_pango(*value);
	if (st.family.empty())
		st.family = "Sans";

	xmlNode *theme = ensure_child(root, "theme");
	xmlNode *font = existing;
	if (font == nullptr) {
		font = xmlNewNode(theme->ns, xc("font"));
		xmlAddChild(theme, font);
		xmlSetProp(font, xc("place"), xc(place));
	}
	auto set_child = [&](const char *name, const std::string &text) {
		xmlNode *c = xml::child(font, name);
		if (c == nullptr) {
			c = xmlNewNode(theme->ns, xc(name));
			xmlAddChild(font, c);
		}
		xmlNodeSetContent(c, nullptr);
		xmlNodeAddContent(c, xc(text.c_str()));  /* (escapes; SetContent wouldn't) */
	};
	auto drop_child = [&](const char *name) {
		if (xmlNode *c = xml::child(font, name)) {
			xmlUnlinkNode(c);
			xmlFreeNode(c);
		}
	};
	set_child("name", st.family);
	/* rc.xml's size is whole points. */
	if (st.size > 0)
		set_child("size", std::to_string(static_cast<int>(st.size + 0.5)));
	/* Openbox's bold and normal; the other weights by name (Waybox's). */
	std::string weight = "normal";
	if (st.weight != 400) {
		int w = wb::font::nearest_weight(st.weight);
		weight = w == 700 ? "bold" : "normal";
		for (const wb::font::Named &n : wb::font::weights())
			if (n.value == w && w != 400 && w != 700)
				weight = n.fc;
	}
	set_child("weight", weight);
	/* Openbox's <slant>: written when italic, or when it was there. */
	if (st.italic)
		set_child("slant", "italic");
	else if (xml::child(font, "slant") != nullptr)
		set_child("slant", "normal");
	/* Waybox's <width> (Openbox has none): only when it isn't normal. */
	if (st.width != 100) {
		std::string name = std::to_string(st.width);
		for (const wb::font::Named &n : wb::font::widths())
			if (n.value == wb::font::nearest_width(st.width))
				name = n.fc;
		set_child("width", name);
	} else {
		drop_child("width");
	}
}

}  // namespace

namespace {

/* Write `s` into the document. With a `base`, only the fields that differ
 * from it; without, every field (std::nullopt ones are removed). */
void apply_fields(xmlNode *root, const WayboxSettings &s, const WayboxSettings *base) {
#define WB_CHANGED(field) (base == nullptr || s.field != base->field)
	if (WB_CHANGED(theme_name))
		put_text(root, {"theme", "name"}, s.theme_name);
	if (WB_CHANGED(placement_policy))
		put_text(root, {"placement", "policy"}, s.placement_policy);
	if (WB_CHANGED(margin_top))
		put_text(root, {"margins", "top"}, int_str(s.margin_top));
	if (WB_CHANGED(margin_bottom))
		put_text(root, {"margins", "bottom"}, int_str(s.margin_bottom));
	if (WB_CHANGED(margin_left))
		put_text(root, {"margins", "left"}, int_str(s.margin_left));
	if (WB_CHANGED(margin_right))
		put_text(root, {"margins", "right"}, int_str(s.margin_right));

	if (WB_CHANGED(menu_source))
		put_attr(root, {"waybox", "menu"}, "source", s.menu_source);
	if (WB_CHANGED(menu_submenu_open))
		put_attr(root, {"waybox", "menu"}, "submenuOpen", s.menu_submenu_open);
	if (WB_CHANGED(menu_hover_delay))
		put_attr(root, {"waybox", "menu"}, "hoverDelay", int_str(s.menu_hover_delay));
	if (WB_CHANGED(menu_wrap))
		put_attr(root, {"waybox", "menu"}, "wrap", bool_opt_str(s.menu_wrap));
	if (WB_CHANGED(menu_icons))
		put_attr(root, {"waybox", "menu"}, "icons", bool_opt_str(s.menu_icons));

	if (WB_CHANGED(switcher_order))
		put_attr(root, {"waybox", "switcher"}, "order", s.switcher_order);
	if (WB_CHANGED(switcher_osd))
		put_attr(root, {"waybox", "switcher"}, "osd", bool_opt_str(s.switcher_osd));
	if (WB_CHANGED(switcher_wrap))
		put_attr(root, {"waybox", "switcher"}, "wrap", bool_opt_str(s.switcher_wrap));
	if (WB_CHANGED(switcher_icons))
		put_attr(root, {"waybox", "switcher"}, "icons", bool_opt_str(s.switcher_icons));

	if (WB_CHANGED(titlebar_pad_y))
		put_attr(root, {"waybox", "titlebar"}, "paddingY", int_str(s.titlebar_pad_y));
	if (WB_CHANGED(titlebar_button_size))
		put_attr(root, {"waybox", "titlebar"}, "buttonSize",
				int_str(s.titlebar_button_size));
	if (WB_CHANGED(title_layout))
		put_text(root, {"theme", "titleLayout"}, s.title_layout);
	if (WB_CHANGED(icon_theme))
		put_text(root, {"theme", "icons"}, s.icon_theme);
	if (WB_CHANGED(titlebar_resize_grab))
		put_attr(root, {"waybox", "titlebar"}, "resizeGrab",
				int_str(s.titlebar_resize_grab));

	if (WB_CHANGED(font_active_window))
		put_font(root, "ActiveWindow", s.font_active_window);
	if (WB_CHANGED(font_inactive_window))
		put_font(root, "InactiveWindow", s.font_inactive_window);
	if (WB_CHANGED(font_menu_header))
		put_font(root, "MenuHeader", s.font_menu_header);
	if (WB_CHANGED(font_menu_item))
		put_font(root, "MenuItem", s.font_menu_item);
	if (WB_CHANGED(font_osd))
		put_font(root, "ActiveOnScreenDisplay", s.font_osd);

	if (WB_CHANGED(desktops_number))
		put_text(root, {"desktops", "number"}, int_str(s.desktops_number));
	if (WB_CHANGED(desktop_names))
		put_names(root, s.desktop_names);
	if (WB_CHANGED(desktop_popup_time))
		put_text(root, {"desktops", "popupTime"}, int_str(s.desktop_popup_time));

	if (WB_CHANGED(edge_tiling))
		put_attr(root, {"waybox", "edgeTiling"}, "enabled", bool_opt_str(s.edge_tiling));
	if (WB_CHANGED(edge_tiling_range))
		put_attr(root, {"waybox", "edgeTiling"}, "range", int_str(s.edge_tiling_range));

	if (WB_CHANGED(hdr_outputs))
		put_attr(root, {"waybox", "hdr"}, "outputs", s.hdr_outputs);
	/* The pointer's theme and size are one thing: a change to either writes
	 * both. (wbconf shows GTK's theme where rc.xml has none; a new size
	 * alone would otherwise leave Waybox on a theme other than the one
	 * shown.) */
	if (WB_CHANGED(cursor_theme) || WB_CHANGED(cursor_size)) {
		put_attr(root, {"waybox", "cursor"}, "theme", s.cursor_theme);
		put_attr(root, {"waybox", "cursor"}, "size", s.cursor_size);
	}
	if (WB_CHANGED(xwayland))
		put_attr(root, {"waybox", "xwayland"}, "enabled", bool_opt_str(s.xwayland));
	if (WB_CHANGED(idle_screen_off))
		put_attr(root, {"waybox", "idle"}, "screenOff", int_str(s.idle_screen_off));
	if (WB_CHANGED(startup))
		put_startup(root, s.startup, base ? &base->startup : nullptr);
	if (WB_CHANGED(input_method)) {
		/* Rewritten whole: it's one element. */
		if (xmlNode *old = find_path(root, {"waybox", "inputMethod"}))
			unlink_element(old);
		if (s.input_method) {
			xmlNode *im = new_child(ensure_path(root, {"waybox"}), "inputMethod");
			xmlSetProp(im, xc("command"), xc(s.input_method->command.c_str()));
			for (const auto &[name, value] : s.input_method->env) {
				xmlNode *e = new_child(im, "env");
				xmlSetProp(e, xc("name"), xc(name.c_str()));
				xmlSetProp(e, xc("value"), xc(value.c_str()));
			}
		}
	}
	if (WB_CHANGED(virtual_input))
		put_attr(root, {"waybox", "virtualInput"}, "allow", s.virtual_input);
	/* <keyboard><xkb> and <mouse><libinput>: one element per setting. */
	auto put_children = [&](const char *a, const char *b,
			const std::map<std::string, std::string> &now,
			const std::map<std::string, std::string> &was) {
		for (const auto &[key, value] : now) {
			auto it = was.find(key);
			if (base == nullptr || it == was.end() || it->second != value)
				put_text(root, {a, b, key.c_str()}, value);
		}
		for (const auto &[key, value] : was)
			if (!now.contains(key))
				put_text(root, {a, b, key.c_str()}, std::nullopt);
		/* Drop the block once it is empty. */
		xmlNode *block = find_path(root, {a, b});
		bool empty = block != nullptr;
		for (xmlNode *c = block ? block->children : nullptr; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE)
				empty = false;
		if (empty && (base == nullptr || !was.empty())) {
			xmlUnlinkNode(block);
			xmlFreeNode(block);
		}
	};
	static const std::map<std::string, std::string> none;
	if (WB_CHANGED(xkb))
		put_children("keyboard", "xkb", s.xkb, base ? base->xkb : none);
	if (WB_CHANGED(libinput))
		put_children("mouse", "libinput", s.libinput, base ? base->libinput : none);

	/* Rules are known by the matcher they were read with (`from`): the
	 * same in the base and the settings, whatever they match now. */
	auto in_base = [&](const OutputSetting &out) -> const OutputSetting * {
		if (base == nullptr || out.from.empty())
			return nullptr;
		return find_ptr(base->outputs, out.from, &OutputSetting::from);
	};
	if (base != nullptr || !s.outputs.empty() || find_path(root, {"waybox", "outputs"})) {
		for (const OutputSetting &out : s.outputs) {
			const OutputSetting *was = in_base(out);
			if (base != nullptr && was != nullptr && *was == out)
				continue;
			put_output(root, out, was);
		}
		/* In the base but no longer in the settings (set back to all
		 * automatic): its rule goes. */
		if (base != nullptr)
			for (const OutputSetting &was : base->outputs) {
				if (was.from.empty())
					continue;
				bool kept = false;
				for (const OutputSetting &out : s.outputs)
					kept = kept || out.from == was.from;
				if (!kept) {
					OutputSetting gone = was;
					gone.attrs.clear();
					put_output(root, gone, &was);
				}
			}
	}
#undef WB_CHANGED
}

}  // namespace

void RcDocument::apply(const WayboxSettings &s) {
	if (xmlNode *root = xmlDocGetRootElement(doc_.get()))
		apply_fields(root, s, nullptr);
}

void RcDocument::apply(const WayboxSettings &s, const WayboxSettings &unchanged) {
	if (xmlNode *root = xmlDocGetRootElement(doc_.get()))
		apply_fields(root, s, &unchanged);
}

namespace {

/* `node` and everything in it into namespace `ns` (the document's default,
 * as the elements around it). */
void set_ns_deep(xmlNode *node, xmlNs *ns) {
	for (; node != nullptr; node = node->next)
		if (node->type == XML_ELEMENT_NODE) {
			xmlSetNs(node, ns);
			set_ns_deep(node->children, ns);
		}
}

}  // namespace

std::string RcDocument::snapshot(const std::vector<const char *> &path) const {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	xmlNode *node = root ? find_path(root, path) : nullptr;
	if (node == nullptr)
		return {};
	xmlBufferPtr buf = xmlBufferCreate();
	xmlNodeDump(buf, doc_.get(), node, 0, 0);
	std::string out(reinterpret_cast<const char *>(xmlBufferContent(buf)),
			static_cast<size_t>(xmlBufferLength(buf)));
	xmlBufferFree(buf);
	return out;
}

void RcDocument::restore(const std::vector<const char *> &path, const std::string &xml) {
	xmlDocPtr doc = doc_.get();
	xmlNode *root = xmlDocGetRootElement(doc);
	if (root == nullptr || path.empty())
		return;
	xmlNode *now = find_path(root, path);
	xmlNode *copy = nullptr;
	if (!xml.empty()) {
		/* No network, no entities expanded: it's our own text, but text. */
		xmlDocPtr part = xmlReadMemory(xml.data(), static_cast<int>(xml.size()), nullptr,
				nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
		xmlNode *top = part ? xmlDocGetRootElement(part) : nullptr;
		if (top != nullptr && xmlStrcmp(top->name, xc(path.back())) == 0)
			copy = xmlDocCopyNode(top, doc, 1);
		if (part != nullptr)
			xmlFreeDoc(part);
		if (copy == nullptr)
			return;  /* not what was saved: leave things as they are */
	}
	if (now != nullptr && copy != nullptr) {
		set_ns_deep(copy, now->ns);
		xmlReplaceNode(now, copy);
		xmlFreeNode(now);
	} else if (now != nullptr) {
		xmlUnlinkNode(now);
		xmlFreeNode(now);
	} else if (copy != nullptr) {
		std::vector<const char *> up(path.begin(), path.end() - 1);
		xmlNode *parent = up.empty() ? root : ensure_path(root, up);
		set_ns_deep(copy, parent->ns);
		xmlNode *placed = new_child(parent, reinterpret_cast<const char *>(copy->name));
		xmlReplaceNode(placed, copy);
		xmlFreeNode(placed);
	}
}

std::string RcDocument::to_string() const {
	return xml_edit::to_text(doc_.get(), {prolog_, crlf_});
}

namespace {
RcDocument::Keeper keeper;
}

void RcDocument::set_keeper(Keeper k) {
	keeper = std::move(k);
}

bool RcDocument::save_file(const std::string &path, std::string *error) const {
	namespace fs = std::filesystem;
	auto fail = [error](const std::string &what) {
		if (error != nullptr)
			*error = what;
		return false;
	};
	std::error_code ec;
	/* Follow a symlink to the real file, so the link survives the rename;
	 * one to a file that isn't there (dotfiles not checked out yet) too. */
	fs::path target = resolve_links(path);
	struct stat st {};
	bool existed = ::stat(target.c_str(), &st) == 0;
	if (!existed && fs::is_symlink(fs::symlink_status(target, ec)))
		return fail("could not save " + path + ": it's a link that leads nowhere");
	if (!existed && target != fs::path(path) && !fs::is_directory(target.parent_path(), ec))
		return fail("could not save " + path + ": it's a link to " + target.string() +
				", whose folder isn't there");
	std::string why;
	std::optional<std::string> text = xml_edit::text_to_save(doc_.get(), {prolog_, crlf_}, &why);
	if (!text)
		return fail("could not save " + path + ": " + why);

	if (keeper.before) {
		bool kept = keeper.before(path, &why);
		bool written = kept && wb::write_file_atomic(target.string(), *text, &why);
		if (keeper.after)
			keeper.after();
		return written || fail((kept ? "could not save " : "could not keep the old file: ") + why);
	}
	if (existed) {
		fs::path backup = target;
		backup += ".bak";
		fs::copy_file(target, backup, fs::copy_options::overwrite_existing, ec);
		if (ec)
			return fail("could not keep a backup at " + backup.string() + ": " + ec.message());
	}

	/* A new file of its own beside it (mkstemp: a link or FIFO planted at
	 * a fixed name isn't followed), its mode kept, synced, renamed over. */
	if (!wb::write_file_atomic(target.string(), *text, &why))
		return fail("could not save " + why);
	return true;
}

std::vector<std::string> installed_theme_names() {
	namespace fs = std::filesystem;
	auto env = [](const char *k) -> std::string {
		const char *v = std::getenv(k);
		return v ? v : "";
	};
	/* The themerc search bases, mirroring themerc_search_paths(): use a probe
	 * name and strip the "/<name>/openbox-3/themerc" tail to recover each base
	 * directory, then enumerate the real theme directories under it. */
	std::vector<std::string> probes = themerc_search_paths(
			"\x01", env("HOME"), env("XDG_DATA_HOME"), env("XDG_DATA_DIRS"));
	std::vector<std::string> names;
	for (const std::string &probe : probes) {
		fs::path p(probe);
		/* probe = base/<name>/openbox-3/themerc -> base is three parents up. */
		fs::path base = p.parent_path().parent_path().parent_path();
		std::error_code ec;
		if (!fs::is_directory(base, ec))
			continue;
		/* Non-throwing steps: an unreadable entry is skipped, not fatal. */
		fs::directory_iterator it(base, ec), end;
		for (; !ec && it != end; it.increment(ec)) {
			const fs::directory_entry &e = *it;
			std::error_code eec;
			if (!e.is_directory(eec))
				continue;
			fs::path themerc = e.path() / "openbox-3" / "themerc";
			if (fs::exists(themerc, ec))
				names.push_back(e.path().filename().string());
		}
	}
	std::ranges::sort(names);
	names.erase(std::unique(names.begin(), names.end()), names.end());
	return names;
}

namespace {

std::vector<std::string> split_path(const std::string &path) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start <= path.size()) {
		size_t slash = path.find('/', start);
		std::string part = path.substr(start, slash == std::string::npos
				? std::string::npos : slash - start);
		if (!part.empty())
			out.push_back(part);
		if (slash == std::string::npos)
			break;
		start = slash + 1;
	}
	return out;
}

std::vector<const char *> c_path(const std::vector<std::string> &parts) {
	std::vector<const char *> out;
	for (const std::string &p : parts)
		out.push_back(p.c_str());
	return out;
}

/* Remove `node` and then each ancestor left without attributes or element
 * children, up to (not including) the root. */
void prune_empty(xmlNode *root, xmlNode *node) {
	while (node != nullptr && node != root) {
		bool empty = node->properties == nullptr;
		for (xmlNode *c = node->children; empty && c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE || c->type == XML_COMMENT_NODE ||
					(c->type == XML_TEXT_NODE && !xmlIsBlankNode(c)))
				empty = false;
		if (!empty)
			return;
		xmlNode *parent = node->parent;
		unlink_element(node);
		node = parent;
	}
}

}  // namespace

std::optional<std::string> RcDocument::get(const RcLocation &at) const {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr)
		return std::nullopt;
	if (!at.font.empty())
		return read_font(root, at.font.c_str());
	std::vector<std::string> parts = split_path(at.path);
	xmlNode *node = find_path(root, c_path(parts));
	if (node == nullptr)
		return std::nullopt;
	if (!at.item.empty()) {
		std::string lines;
		bool any = false;
		for (xmlNode *c = node->children; c != nullptr; c = c->next)
			if (is_element(c, at.item.c_str())) {
				lines += (any ? "\n" : "") + xml::text(c).value_or("");
				any = true;
			}
		return any ? std::optional<std::string>(lines) : std::nullopt;
	}
	if (!at.attr.empty())
		return xml::attr(node, at.attr.c_str());
	return xml::text(node);
}

void RcDocument::set(const RcLocation &at, const std::optional<std::string> &value) {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr)
		return;
	if (!at.font.empty()) {
		put_font(root, at.font.c_str(), value);
		return;
	}
	std::vector<std::string> parts = split_path(at.path);
	if (parts.empty())
		return;
	std::vector<const char *> path = c_path(parts);
	if (!at.item.empty()) {
		xmlNode *list = find_path(root, path);
		if (list != nullptr) {
			for (xmlNode *c = list->children; c != nullptr;) {
				xmlNode *next = c->next;
				if (is_element(c, at.item.c_str()))
					unlink_element(c);
				c = next;
			}
		}
		if (!value) {
			prune_empty(root, list);
			return;
		}
		list = ensure_path(root, path);
		size_t start = 0;
		while (list != nullptr && start <= value->size()) {
			size_t nl = value->find('\n', start);
			std::string line = value->substr(start, nl == std::string::npos
					? std::string::npos : nl - start);
			xmlNode *item = new_child(list, at.item.c_str());
			xmlNodeAddContent(item, xc(line.c_str()));
			if (nl == std::string::npos)
				break;
			start = nl + 1;
		}
		return;
	}
	if (!at.attr.empty()) {
		put_attr(root, path, at.attr.c_str(), value);
		if (!value)
			prune_empty(root, find_path(root, path));
		return;
	}
	if (value) {
		put_text(root, path, value);
	} else if (xmlNode *node = find_path(root, path)) {
		xmlNode *parent = node->parent;
		unlink_element(node);
		prune_empty(root, parent);
	}
}

namespace {

/* A keybind's command if its only action is Execute (a <command> or
 * <execute> child), else nullopt. */
std::optional<std::string> execute_command(xmlNode *keybind) {
	xmlNode *only = nullptr;
	for (xmlNode *c = keybind->children; c != nullptr; c = c->next) {
		if (c->type != XML_ELEMENT_NODE)
			continue;
		if (only != nullptr || !is_element(c, "action"))
			return std::nullopt;
		only = c;
	}
	if (only == nullptr || xml::attr(only, "name").value_or("") != "Execute")
		return std::nullopt;
	xmlNode *cmd = xml::child(only, "command");
	if (cmd == nullptr)
		cmd = xml::child(only, "execute");
	if (cmd == nullptr)
		return std::nullopt;
	return trimmed(xml::text(cmd).value_or(""));
}

xmlNode *find_keybind(xmlNode *root, const std::string &key) {
	xmlNode *kb = find_path(root, {"keyboard"});
	for (xmlNode *c = kb ? kb->children : nullptr; c != nullptr; c = c->next)
		if (is_element(c, "keybind") && xml::attr(c, "key").value_or("") == key)
			return c;
	return nullptr;
}

}  // namespace

std::vector<std::pair<std::string, std::string>> RcDocument::execute_keybinds() const {
	std::vector<std::pair<std::string, std::string>> out;
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	xmlNode *kb = root ? find_path(root, {"keyboard"}) : nullptr;
	for (xmlNode *c = kb ? kb->children : nullptr; c != nullptr; c = c->next) {
		if (!is_element(c, "keybind"))
			continue;
		if (auto cmd = execute_command(c))
			out.emplace_back(xml::attr(c, "key").value_or(""), *cmd);
	}
	return out;
}

std::vector<std::string> RcDocument::keybind_keys() const {
	std::vector<std::string> out;
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	xmlNode *kb = root ? find_path(root, {"keyboard"}) : nullptr;
	for (xmlNode *c = kb ? kb->children : nullptr; c != nullptr; c = c->next)
		if (is_element(c, "keybind"))
			out.push_back(xml::attr(c, "key").value_or(""));
	return out;
}

void RcDocument::set_keybind(const std::string &key, const std::optional<std::string> &command) {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr || key.empty())
		return;
	xmlNode *existing = find_keybind(root, key);
	if (!command) {
		if (existing != nullptr && execute_command(existing))
			unlink_element(existing);
		return;
	}
	xmlNode *bind = existing;
	if (bind == nullptr) {
		bind = new_child(ensure_path(root, {"keyboard"}), "keybind");
		xmlSetProp(bind, xc("key"), xc(key.c_str()));
	} else {
		/* What the key did before goes. */
		for (xmlNode *c = bind->children; c != nullptr;) {
			xmlNode *next = c->next;
			xmlUnlinkNode(c);
			xmlFreeNode(c);
			c = next;
		}
	}
	xmlNode *action = new_child(bind, "action");
	xmlSetProp(action, xc("name"), xc("Execute"));
	xmlNode *cmd = xmlNewNode(action->ns, xc("command"));
	xmlNodeAddContent(cmd, xc(command->c_str()));
	xmlAddChild(action, cmd);
}

namespace {

/* <action>s read and written as the editors have them (xml_edit, shared
 * with menu.xml's editor). */
std::vector<BoundAction> read_actions(xmlNode *parent) {
	return xml_edit::read_actions(parent);
}

bool any_advanced(const std::vector<BoundAction> &actions) {
	return std::ranges::any_of(actions, &BoundAction::advanced);
}

void write_actions(xmlNode *parent, const std::vector<BoundAction> &actions) {
	xml_edit::write_actions(parent, actions);
}

/* A keybind's repeat="…" said yes (as Waybox reads it). */
bool repeat_on(xmlNode *keybind) {
	std::string r = xml::attr(keybind, "repeat").value_or("");
	std::transform(r.begin(), r.end(), r.begin(), [](unsigned char ch) { return std::tolower(ch); });
	return r == "yes" || r == "true" || r == "on" || r == "1";
}

/* repeat="yes" written, or (off) a yes taken away; an explicit "no" kept. */
void write_repeat(xmlNode *keybind, bool repeat) {
	if (repeat)
		xmlSetProp(keybind, xc("repeat"), xc("yes"));
	else if (repeat_on(keybind))
		xmlUnsetProp(keybind, xc("repeat"));
}

void collect_keys(xmlNode *parent, std::vector<std::string> &chain, std::vector<KeyBinding> &out) {
	for (xmlNode *c = parent->children; c != nullptr; c = c->next) {
		if (!is_element(c, "keybind"))
			continue;
		chain.push_back(xml::attr(c, "key").value_or(""));
		bool nested = false;
		for (xmlNode *g = c->children; g != nullptr; g = g->next)
			if (is_element(g, "keybind"))
				nested = true;
		if (nested)
			collect_keys(c, chain, out);
		else
			out.push_back({chain, read_actions(c), repeat_on(c)});
		chain.pop_back();
	}
}

/* The <keybind> at the end of `chain` under `kb`, or nullptr. */
bool has_child(xmlNode *n, const char *name) {
	for (xmlNode *c = n->children; c != nullptr; c = c->next)
		if (is_element(c, name))
			return true;
	return false;
}

/* Every binding at the end of `chain`, in document order (two bindings
 * can have the same keys): a <keybind> there that isn't a chain's start,
 * as keybindings() lists them. */
void chain_ends(xmlNode *at, const std::vector<std::string> &chain, size_t i,
		std::vector<xmlNode *> &out) {
	for (xmlNode *c = at->children; c != nullptr; c = c->next) {
		if (!is_element(c, "keybind") || xml::attr(c, "key").value_or("") != chain[i])
			continue;
		if (i + 1 == chain.size()) {
			if (!has_child(c, "keybind"))
				out.push_back(c);
		} else {
			chain_ends(c, chain, i + 1, out);
		}
	}
}

/* The binding on `chain`: the one running `actions` when given and two
 * share the keys, else the first. */
xmlNode *find_chain(xmlNode *kb, const std::vector<std::string> &chain,
		const std::vector<BoundAction> *actions = nullptr) {
	if (kb == nullptr || chain.empty())
		return nullptr;
	std::vector<xmlNode *> ends;
	chain_ends(kb, chain, 0, ends);
	if (actions != nullptr)
		for (xmlNode *n : ends)
			if (read_actions(n) == *actions)
				return n;
	return ends.empty() ? nullptr : ends.front();
}

/* Remove `node`, then any chain keys left with nothing in them. */
void remove_with_empty_parents(xmlNode *node) {
	xmlNode *parent = node->parent;
	unlink_element(node);
	while (parent != nullptr && is_element(parent, "keybind")) {
		bool empty = true;
		for (xmlNode *c = parent->children; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE)
				empty = false;
		if (!empty)
			break;
		xmlNode *up = parent->parent;
		unlink_element(parent);
		parent = up;
	}
}

/* The <mousebind> for `m`: should two share its place, button and event,
 * the one running m's actions; else the first. */
xmlNode *find_mousebind(xmlNode *root, const MouseBinding &m) {
	xmlNode *mouse = find_path(root, {"mouse"});
	xmlNode *first = nullptr;
	for (xmlNode *ctx = mouse ? mouse->children : nullptr; ctx != nullptr; ctx = ctx->next) {
		if (!is_element(ctx, "context") || xml::attr(ctx, "name").value_or("") != m.context)
			continue;
		for (xmlNode *b = ctx->children; b != nullptr; b = b->next)
			if (is_element(b, "mousebind") &&
					xml::attr(b, "button").value_or("") == m.button &&
					xml::attr(b, "action").value_or("") == m.event) {
				if (read_actions(b) == m.actions)
					return b;
				if (first == nullptr)
					first = b;
			}
	}
	return first;
}

}  // namespace

std::vector<KeyBinding> RcDocument::keybindings() const {
	std::vector<KeyBinding> out;
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	xmlNode *kb = root ? find_path(root, {"keyboard"}) : nullptr;
	if (kb != nullptr) {
		std::vector<std::string> chain;
		collect_keys(kb, chain, out);
	}
	return out;
}

std::vector<MouseBinding> RcDocument::mousebindings() const {
	std::vector<MouseBinding> out;
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	xmlNode *mouse = root ? find_path(root, {"mouse"}) : nullptr;
	for (xmlNode *ctx = mouse ? mouse->children : nullptr; ctx != nullptr; ctx = ctx->next) {
		if (!is_element(ctx, "context"))
			continue;
		std::string name = xml::attr(ctx, "name").value_or("");
		for (xmlNode *b = ctx->children; b != nullptr; b = b->next)
			if (is_element(b, "mousebind"))
				out.push_back({name, xml::attr(b, "button").value_or(""),
						xml::attr(b, "action").value_or(""), read_actions(b)});
	}
	return out;
}

bool RcDocument::set_keybinding(const std::vector<std::string> &was,
		const std::optional<KeyBinding> &now, const std::vector<BoundAction> *was_actions) {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr || (now && (now->chain.empty() || any_advanced(now->actions))))
		return false;
	xmlNode *kb = find_path(root, {"keyboard"});
	xmlNode *old = was.empty() || kb == nullptr ? nullptr : find_chain(kb, was, was_actions);
	if (old != nullptr && any_advanced(read_actions(old)))
		return false;  /* only rc.xml edits those */
	/* key="W-a W-b" (Openbox's alternatives): rc.xml's too. */
	if (std::ranges::any_of(was, [](const std::string &k) {
			return wb::contains(k, ' '); }))
		return false;
	if (!was.empty() && old == nullptr)
		return false;
	/* The same keys: actions replaced where it stands (comments kept). */
	if (old != nullptr && now && now->chain == was) {
		write_actions(old, now->actions);
		write_repeat(old, now->repeat);
		return true;
	}
	if (old != nullptr)
		remove_with_empty_parents(old);
	if (!now)
		return true;
	/* Added, never merged into another binding: down the chain, a key
	 * reused only where it's a chain's start and nothing else (the first
	 * such, the one Waybox goes into); the last key always its own
	 * <keybind>. Another binding on the same keys is kept beside it
	 * (Waybox runs the first; wbconf says which). */
	xmlNode *at = ensure_path(root, {"keyboard"});
	for (size_t i = 0; i < now->chain.size(); ++i) {
		const std::string &key = now->chain[i];
		bool last = i + 1 == now->chain.size();
		xmlNode *next = nullptr;
		for (xmlNode *c = at->children; c != nullptr && !last && next == nullptr; c = c->next)
			if (is_element(c, "keybind") && xml::attr(c, "key").value_or("") == key &&
					!has_child(c, "action"))
				next = c;
		if (next == nullptr) {
			next = new_child(at, "keybind");
			xmlSetProp(next, xc("key"), xc(key.c_str()));
		}
		at = next;
	}
	write_actions(at, now->actions);
	write_repeat(at, now->repeat);
	return true;
}

namespace {

/* The <application> elements under <applications>, in order. */
std::vector<xmlNode *> app_nodes(xmlNode *root) {
	std::vector<xmlNode *> out;
	xmlNode *apps = root != nullptr ? find_path(root, {"applications"}) : nullptr;
	for (xmlNode *c = apps != nullptr ? apps->children : nullptr; c != nullptr; c = c->next)
		if (is_element(c, "application"))
			out.push_back(c);
	return out;
}

}  // namespace

std::vector<std::optional<size_t>> find_app_rules(const std::vector<AppRule> &was,
		const std::vector<AppRule> &now) {
	std::vector<std::optional<size_t>> out(was.size());
	for (size_t i = 0; i < was.size(); ++i) {
		/* Among equals, the same one of them: they're all still there. */
		auto nth = std::count(was.begin(), was.begin() + static_cast<long>(i), was[i]);
		if (std::ranges::count(was, was[i]) != std::ranges::count(now, was[i]))
			continue;
		for (size_t k = 0; k < now.size() && !out[i]; ++k)
			if (now[k] == was[i] && nth-- == 0)
				out[i] = k;
	}
	return out;
}

std::vector<AppRuleEntry> RcDocument::app_rules() const {
	std::vector<AppRuleEntry> out;
	for (xmlNode *n : app_nodes(xmlDocGetRootElement(doc_.get()))) {
		AppRuleXml r = read_app_rule(n);
		out.push_back({std::move(r.rule), std::move(r.kept), r.position_kept});
	}
	return out;
}

bool RcDocument::set_app_rule(std::optional<size_t> index, const std::optional<AppRule> &now) {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr)
		return false;
	std::vector<xmlNode *> nodes = app_nodes(root);
	if (index) {
		if (*index >= nodes.size())
			return false;
		xmlNode *n = nodes[*index];
		if (!now) {
			unlink_element(n);
			return true;
		}
		write_app_rule(n, *now, read_app_rule(n).position_kept);
		return true;
	}
	if (!now)
		return false;
	xmlNode *n = new_child(ensure_path(root, {"applications"}), "application");
	if (n == nullptr)
		return false;
	write_app_rule(n, *now, false);
	return true;
}

bool RcDocument::move_app_rule(size_t from, size_t to) {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	std::vector<xmlNode *> nodes = app_nodes(root);
	if (from >= nodes.size() || to >= nodes.size())
		return false;
	if (from == to)
		return true;
	xmlNode *n = nodes[from];
	/* With the whitespace before it, so the indentation moves along. */
	xmlNode *space = n->prev != nullptr && xmlIsBlankNode(n->prev) ? n->prev : nullptr;
	xmlNode *anchor = nodes[to];
	xmlUnlinkNode(n);
	if (space != nullptr)
		xmlUnlinkNode(space);
	if (to < from) {
		/* Before the rule now at `to` (and before its indentation). */
		xmlNode *before = anchor->prev != nullptr && xmlIsBlankNode(anchor->prev) ? anchor->prev
				: anchor;
		if (space != nullptr)
			xmlAddPrevSibling(before, space);
		xmlAddPrevSibling(before, n);
	} else {
		xmlAddNextSibling(anchor, n);
		if (space != nullptr)
			xmlAddPrevSibling(n, space);
	}
	return true;
}

bool RcDocument::set_mousebinding(const std::optional<MouseBinding> &was,
		const std::optional<MouseBinding> &now) {
	xmlNode *root = xmlDocGetRootElement(doc_.get());
	if (root == nullptr || (now && any_advanced(now->actions)))
		return false;
	xmlNode *old = was ? find_mousebind(root, *was) : nullptr;
	if (was && old == nullptr)
		return false;
	if (old != nullptr && any_advanced(read_actions(old)))
		return false;
	/* Several buttons or places in one (Openbox's alternatives): rc.xml's. */
	if (was && (wb::contains(was->context, ' ') ||
			wb::contains(was->button, ' ')))
		return false;
	bool same_place = was && now && was->context == now->context &&
			was->button == now->button && was->event == now->event;
	if (old != nullptr && same_place) {
		write_actions(old, now->actions);
		return true;
	}
	if (old != nullptr) {
		xmlNode *ctx = old->parent;
		unlink_element(old);
		bool empty = true;
		for (xmlNode *c = ctx->children; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE)
				empty = false;
		if (empty)
			unlink_element(ctx);
	}
	if (!now)
		return true;
	xmlNode *mouse = ensure_path(root, {"mouse"});
	xmlNode *ctx = nullptr;
	for (xmlNode *c = mouse->children; c != nullptr; c = c->next)
		if (is_element(c, "context") && xml::attr(c, "name").value_or("") == now->context)
			ctx = c;
	if (ctx == nullptr) {
		ctx = new_child(mouse, "context");
		xmlSetProp(ctx, xc("name"), xc(now->context.c_str()));
	}
	xmlNode *b = new_child(ctx, "mousebind");
	xmlSetProp(b, xc("button"), xc(now->button.c_str()));
	xmlSetProp(b, xc("action"), xc(now->event.c_str()));
	write_actions(b, now->actions);
	return true;
}

}  // namespace wb
