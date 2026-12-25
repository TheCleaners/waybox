#ifndef WB_XML_EDIT_HPP
#define WB_XML_EDIT_HPP

/*
 * Editing Openbox XML files in place (rc.xml, menu.xml) with libxml2:
 * new elements on lines of their own, removed ones with their indentation,
 * and <action> elements read and written as the editors have them. Shared
 * by RcDocument (wbconf.cpp) and MenuDocument (menu_doc.cpp).
 */
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <libxml/tree.h>

#include "waybox/action_catalog.hpp"
#include "waybox/xml_ptr.hpp"

namespace wb::xml_edit {

using xml::attr;
using xml::is_element;
void set_attr(xmlNode *n, const char *name, const std::string &value);  /* "" removes it */

/* A new element at the end of `parent`, on its own line, indented one
 * level past it. */
xmlNode *add_child(xmlNode *parent, const char *name);
/* `node` (detached, or new) put before `before` among its siblings, on its
 * own line; nullptr `before`: at the end of `parent`. */
void insert_before(xmlNode *parent, xmlNode *node, xmlNode *before);
/* Removed (and freed), with the whitespace that indented it. */
void remove(xmlNode *node);
/* Detached (not freed), with the whitespace that indented it. */
void detach(xmlNode *node);

/* <action>s: simple options (elements holding only text); anything more
 * (If, ForEach, nested elements) advanced. */
std::vector<BoundAction> read_actions(xmlNode *parent);
/* `parent`'s actions made `actions` (its other children kept): those there
 * already keep their elements as written (an advanced one's insides, its
 * attributes, comments), a changed one is changed in place. */
void write_actions(xmlNode *parent, const std::vector<BoundAction> &actions);

/* How a file was written, where libxml2 doesn't keep it. */
struct TextStyle {
	std::string prolog;  /* its <?xml ...?> line, and the blanks after it */
	bool crlf = false;
};
TextStyle text_style(std::string_view text);
/* The document as text, in that style: in the encoding it declares, or
 * UTF-8. "" when libxml2 can't write it. */
std::string to_text(xmlDoc *doc, const TextStyle &style);
/* The same, to put in the file's place: nullopt, with why, unless it can be
 * read again (an encoding libxml2 reads but doesn't write). */
std::optional<std::string> text_to_save(xmlDoc *doc, const TextStyle &style, std::string *why);

}  // namespace wb::xml_edit

#endif /* WB_XML_EDIT_HPP */
