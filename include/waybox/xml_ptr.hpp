#pragma once

/* libxml2 for C++: what it hands out, owned and freed its own way, and the
 * few lookups every reader of Openbox's XML (rc.xml, menu.xml, application
 * rules) needs. Header-only: each user links libxml2 already.
 *
 *   wb::xml::Doc doc{xmlReadMemory(...)};
 *   if (xmlNode *app = wb::xml::child(root, "application"))
 *       std::string cls = wb::xml::attr(app, "class").value_or("");
 */

#include <libxml/tree.h>
#include <libxml/xpath.h>

#include <cstring>
#include <memory>
#include <optional>
#include <string>

namespace wb::xml {

struct DocFree {
	void operator()(xmlDoc *d) const { xmlFreeDoc(d); }
};
struct CharsFree {
	void operator()(xmlChar *p) const { xmlFree(p); }
};
struct XPathFree {
	void operator()(xmlXPathObject *o) const { xmlXPathFreeObject(o); }
};
struct XPathContextFree {
	void operator()(xmlXPathContext *c) const { xmlXPathFreeContext(c); }
};
using Doc = std::unique_ptr<xmlDoc, DocFree>;
using Chars = std::unique_ptr<xmlChar, CharsFree>;
using XPathResult = std::unique_ptr<xmlXPathObject, XPathFree>;
using XPathContext = std::unique_ptr<xmlXPathContext, XPathContextFree>;

/* A C string as libxml2's xmlChar. */
inline const xmlChar *xc(const char *s) {
	return reinterpret_cast<const xmlChar *>(s);
}

/* An element named `name` (namespace-agnostic). */
inline bool is_element(const xmlNode *n, const char *name) {
	return n != nullptr && n->type == XML_ELEMENT_NODE &&
			std::strcmp(reinterpret_cast<const char *>(n->name), name) == 0;
}

/* The first element child of `parent` named `name`, or nullptr (a null
 * parent too). */
inline xmlNode *child(const xmlNode *parent, const char *name) {
	if (parent == nullptr)
		return nullptr;
	for (xmlNode *c = parent->children; c != nullptr; c = c->next)
		if (is_element(c, name))
			return c;
	return nullptr;
}

/* An attribute's value; nothing if it isn't there (or no node). */
inline std::optional<std::string> attr(const xmlNode *n, const char *name) {
	if (n == nullptr)
		return std::nullopt;
	Chars v(xmlGetProp(n, xc(name)));
	if (!v)
		return std::nullopt;
	return std::string(reinterpret_cast<const char *>(v.get()));
}

/* A node's text (all of it, as written); nothing for no node. */
inline std::optional<std::string> text(const xmlNode *n) {
	if (n == nullptr)
		return std::nullopt;
	Chars v(xmlNodeGetContent(n));
	if (!v)
		return std::nullopt;
	return std::string(reinterpret_cast<const char *>(v.get()));
}

}  // namespace wb::xml
