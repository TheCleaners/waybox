#include "waybox/xml_edit.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <utility>

#include <libxml/parser.h>

namespace wb::xml_edit {

namespace {

const xmlChar *xc(const char *s) {
	return reinterpret_cast<const xmlChar *>(s);
}

int depth_of(const xmlNode *n) {
	int depth = 0;
	for (const xmlNode *p = n; p != nullptr && p->parent != nullptr &&
			p->parent->type == XML_ELEMENT_NODE; p = p->parent)
		++depth;
	return depth;
}

std::string trimmed(const std::string &s) {
	size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos)
		return {};
	return s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

}  // namespace

void set_attr(xmlNode *n, const char *name, const std::string &value) {
	if (value.empty())
		xmlUnsetProp(n, xc(name));
	else
		xmlSetProp(n, xc(name), xc(value.c_str()));
}

/* The whitespace before `n` on its line ("\n    "), if it starts a line. */
std::optional<std::string> line_start(const xmlNode *n) {
	if (n == nullptr || n->prev == nullptr || !xmlIsBlankNode(n->prev))
		return std::nullopt;
	xmlChar *t = xmlNodeGetContent(n->prev);
	std::string s = t != nullptr ? reinterpret_cast<const char *>(t) : "";
	xmlFree(t);
	size_t nl = s.rfind('\n');
	if (nl == std::string::npos)
		return std::nullopt;
	return s.substr(nl);
}

void insert_before(xmlNode *parent, xmlNode *node, xmlNode *before) {
	/* Its indentation: as its siblings have it (files differ: menu.xml's
	 * top-level menus start at the margin, rc.xml's sections don't); with
	 * none, one level past the parent. */
	std::optional<std::string> sib;
	for (xmlNode *c = parent->children; c != nullptr && !sib; c = c->next)
		if (c->type == XML_ELEMENT_NODE)
			sib = line_start(c);
	/* With none: two spaces past the parent's own line, or past its depth. */
	std::optional<std::string> own_line = line_start(parent);
	std::string indent = sib ? *sib : own_line ? *own_line + "  "
			: "\n" + std::string(static_cast<size_t>(depth_of(parent) + 1) * 2, ' ');
	if (before != nullptr) {
		/* Before `before`'s own indentation, so each keeps its line. */
		xmlNode *at = before->prev != nullptr && xmlIsBlankNode(before->prev) ? before->prev
				: before;
		xmlAddPrevSibling(at, xmlNewText(xc(indent.c_str())));
		xmlAddPrevSibling(at, node);
		return;
	}
	xmlNode *last = parent->last;
	if (last != nullptr && xmlIsBlankNode(last)) {
		xmlAddPrevSibling(last, xmlNewText(xc(indent.c_str())));
		xmlAddPrevSibling(last, node);
	} else {
		xmlAddChild(parent, xmlNewText(xc(indent.c_str())));
		xmlAddChild(parent, node);
		/* The closing tag where the opening one is. */
		std::optional<std::string> own = line_start(parent);
		std::string close = own ? *own
				: "\n" + std::string(static_cast<size_t>(depth_of(parent)) * 2, ' ');
		xmlAddChild(parent, xmlNewText(xc(close.c_str())));
	}
}

xmlNode *add_child(xmlNode *parent, const char *name) {
	xmlNode *node = xmlNewNode(parent->ns, xc(name));
	if (node != nullptr)
		insert_before(parent, node, nullptr);
	return node;
}

void detach(xmlNode *node) {
	xmlNode *prev = node->prev;
	if (prev != nullptr && xmlIsBlankNode(prev)) {
		xmlUnlinkNode(prev);
		xmlFreeNode(prev);
	}
	xmlUnlinkNode(node);
}

void remove(xmlNode *node) {
	detach(node);
	xmlFreeNode(node);
}

namespace {

BoundAction read_action(xmlNode *action) {
	BoundAction a;
	a.name = attr(action, "name").value_or("");
	if (a.name == "If" || a.name == "ForEach")
		a.advanced = true;
	for (xmlNode *c = action->children; c != nullptr; c = c->next) {
		if (c->type != XML_ELEMENT_NODE)
			continue;
		for (xmlNode *g = c->children; g != nullptr; g = g->next)
			if (g->type == XML_ELEMENT_NODE)
				a.advanced = true;
		xmlChar *t = xmlNodeGetContent(c);
		std::string text = t != nullptr ? reinterpret_cast<const char *>(t) : "";
		xmlFree(t);
		a.options.emplace_back(reinterpret_cast<const char *>(c->name), trimmed(text));
	}
	return a;
}

std::vector<xmlNode *> action_nodes(xmlNode *parent) {
	std::vector<xmlNode *> out;
	for (xmlNode *c = parent->children; c != nullptr; c = c->next)
		if (is_element(c, "action"))
			out.push_back(c);
	return out;
}

/* `a` in the element `was` was read from. The same options in the same
 * order: only the text of those that differ (comments between them stay);
 * else they're all written again. */
void rewrite_action(xmlNode *node, const BoundAction &was, const BoundAction &a) {
	xmlSetProp(node, xc("name"), xc(a.name.c_str()));
	auto set_text = [](xmlNode *o, const std::string &v) {
		xmlNodeSetContent(o, nullptr);
		xmlNodeAddContent(o, xc(v.c_str()));  /* (escapes; SetContent wouldn't) */
	};
	if (!was.advanced && std::ranges::equal(was.options, a.options, {}, &std::pair<std::string, std::string>::first,
			&std::pair<std::string, std::string>::first)) {
		size_t i = 0;
		for (xmlNode *c = node->children; c != nullptr; c = c->next)
			if (c->type == XML_ELEMENT_NODE && i < a.options.size()) {
				if (was.options[i].second != a.options[i].second)
					set_text(c, a.options[i].second);
				++i;
			}
		return;
	}
	xmlNodeSetContent(node, nullptr);
	for (const auto &[k, v] : a.options) {
		xmlNode *o = xmlNewNode(node->ns, xc(k.c_str()));
		set_text(o, v);
		xmlAddChild(node, o);
	}
}

}  // namespace

std::vector<BoundAction> read_actions(xmlNode *parent) {
	std::vector<BoundAction> out;
	for (xmlNode *n : action_nodes(parent))
		out.push_back(read_action(n));
	return out;
}

void write_actions(xmlNode *parent, const std::vector<BoundAction> &actions) {
	const std::vector<xmlNode *> nodes = action_nodes(parent);
	const std::vector<BoundAction> was = read_actions(parent);
	/* Each action that's there already keeps its element, untouched. */
	std::vector<std::optional<size_t>> from(actions.size());
	std::vector<bool> used(nodes.size(), false);
	size_t next = 0;
	for (size_t j = 0; j < actions.size(); ++j)
		for (size_t k = next; k < was.size(); ++k)
			if (was[k] == actions[j]) {
				from[j] = k;
				used[k] = true;
				next = k + 1;
				break;
			}
	/* The others: in the element of one that isn't kept, where there's one
	 * between their neighbors, or a new one. */
	size_t free = 0;
	for (size_t j = 0; j < actions.size(); ++j) {
		if (from[j]) {
			free = *from[j] + 1;
			continue;
		}
		size_t end = nodes.size();
		for (size_t i = j + 1; i < actions.size() && end == nodes.size(); ++i)
			if (from[i])
				end = *from[i];
		if (free < end) {
			used[free] = true;
			rewrite_action(nodes[free], was[free], actions[j]);
			++free;
			continue;
		}
		xmlNode *node = xmlNewNode(parent->ns, xc("action"));
		insert_before(parent, node, end < nodes.size() ? nodes[end] : nullptr);
		rewrite_action(node, {}, actions[j]);
	}
	for (size_t k = 0; k < nodes.size(); ++k)
		if (!used[k])
			remove(nodes[k]);
}

TextStyle text_style(std::string_view text) {
	TextStyle style;
	size_t nl = text.find('\n');
	style.crlf = nl != std::string_view::npos && nl > 0 && text[nl - 1] == '\r';
	size_t end = text.starts_with("<?xml") ? text.find("?>") : std::string_view::npos;
	if (end != std::string_view::npos)
		style.prolog = text.substr(0, std::min(text.find_first_not_of(" \t\r\n", end + 2),
				text.size()));
	return style;
}

std::string to_text(xmlDoc *doc, const TextStyle &style) {
	xmlChar *buf = nullptr;
	int size = 0;
	const char *encoding = doc->encoding != nullptr
			? reinterpret_cast<const char *>(doc->encoding) : "UTF-8";
	xmlDocDumpFormatMemoryEnc(doc, &buf, &size, encoding, 0);
	if (buf == nullptr)
		return {};
	std::string out(reinterpret_cast<const char *>(buf), static_cast<size_t>(size));
	xmlFree(buf);
	/* (A line end within a value is written &#13;: these are all lines'.) */
	if (style.crlf) {
		std::string lines;
		for (char c : out) {
			if (c == '\n')
				lines += '\r';
			lines += c;
		}
		out = std::move(lines);
	}
	size_t end = out.starts_with("<?xml") ? out.find("?>") : std::string::npos;
	if (!style.prolog.empty() && end != std::string::npos) {
		end = out.find_first_not_of("\r\n", end + 2);
		out = style.prolog + out.substr(std::min(end, out.size()));
	}
	return out;
}

std::optional<std::string> text_to_save(xmlDoc *doc, const TextStyle &style, std::string *why) {
	std::string out = to_text(doc, style);
	if (!out.empty()) {
		xmlDoc *again = xmlReadMemory(out.data(), static_cast<int>(out.size()), nullptr, nullptr,
				XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
		if (again != nullptr) {
			xmlFreeDoc(again);
			return out;
		}
	}
	if (why != nullptr) {
		*why = "its text can't be written";
		if (doc->encoding != nullptr)
			*why += std::string(" in its encoding (") +
					reinterpret_cast<const char *>(doc->encoding) + ")";
	}
	return std::nullopt;
}

}  // namespace wb::xml_edit
