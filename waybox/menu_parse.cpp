/*
 * Openbox menu.xml parsing (libxml). Produces the pure wb::MenuFile model.
 */
#include "waybox/menu.hpp"
#include "waybox/action_xml.hpp"
#include "waybox/xml_strict.hpp"

#include <cstring>
#include <string>

#include <libxml/parser.h>
#include <libxml/tree.h>

namespace wb {

namespace {

const char *attr(xmlNode *node, const char *name) {
	for (xmlAttr *a = node->properties; a; a = a->next) {
		if (strcmp(reinterpret_cast<const char *>(a->name), name) == 0 &&
				a->children && a->children->content)
			return reinterpret_cast<const char *>(a->children->content);
	}
	return "";
}

bool has_element_children(xmlNode *node) {
	for (xmlNode *c = node->children; c; c = c->next) {
		if (c->type == XML_ELEMENT_NODE)
			return true;
	}
	return false;
}

void parse_menu_node(xmlNode *menu_node, MenuFile &file);

/* An entry's label as Openbox shows it: "_" marks the letter that chooses it
 * and isn't shown (the first one only, before a visible ASCII character or at
 * the end); "__" is an underscore. */
std::string menu_label(std::string_view label) {
	std::string out;
	bool marked = false;
	for (size_t i = 0; i < label.size(); ++i) {
		if (label[i] != '_' || marked) {
			out += label[i];
		} else if (i + 1 < label.size() && label[i + 1] == '_') {
			out += '_';
			++i;
		} else {
			marked = true;
			const bool last = i + 1 == label.size();
			if (!last && (label[i + 1] <= ' ' || label[i + 1] > '~'))
				out += '_';
		}
	}
	return out;
}

/* Parse the items, separators and submenus under `parent` into `menu`,
 * registering nested menu definitions into `file`. */
void parse_menu_children(xmlNode *parent, Menu &menu, MenuFile &file) {
	for (xmlNode *c = parent->children; c; c = c->next) {
		if (c->type != XML_ELEMENT_NODE)
			continue;
		const char *tag = reinterpret_cast<const char *>(c->name);

		if (strcmp(tag, "item") == 0) {
			MenuItem item;
			item.kind = MenuItem::Kind::Entry;
			item.label = menu_label(attr(c, "label"));
			item.icon = attr(c, "icon");
			collect_actions_xml(c->children, item.actions);
			menu.items.push_back(std::move(item));
		} else if (strcmp(tag, "separator") == 0) {
			MenuItem item;
			item.kind = MenuItem::Kind::Separator;
			item.label = attr(c, "label");
			menu.items.push_back(std::move(item));
		} else if (strcmp(tag, "menu") == 0) {
			/* A <menu> with a label, children or a pipe command defines a
			 * submenu; a bare <menu id="..."/> just references one. Either
			 * way it shows as a submenu item pointing at the id. */
			std::string sub_id = attr(c, "id");
			if (has_element_children(c) || attr(c, "label")[0] != '\0' ||
					attr(c, "execute")[0] != '\0' || attr(c, "type")[0] != '\0')
				parse_menu_node(c, file);
			MenuItem item;
			item.kind = MenuItem::Kind::Submenu;
			item.label = menu_label(attr(c, "label"));
			item.icon = attr(c, "icon");
			item.submenu_id = sub_id;
			menu.items.push_back(std::move(item));
		}
	}
}

/* Parse a <menu> definition into a Menu, registering nested menu definitions
 * into `file` and adding submenu references to the parent's items. */
void parse_menu_node(xmlNode *menu_node, MenuFile &file) {
	Menu menu;
	menu.id = attr(menu_node, "id");
	menu.label = menu_label(attr(menu_node, "label"));
	menu.execute = attr(menu_node, "execute");
	menu.type = attr(menu_node, "type");
	if (menu.execute.empty() && menu.type.empty())
		parse_menu_children(menu_node, menu, file);
	file.menus.push_back(std::move(menu));
}

}  // namespace

MenuFile parse_menu_xml(std::string_view contents, std::string *problem, const std::string &name) {
	MenuFile file;
	XmlError err;
	xmlDoc *doc = read_xml_strict(name.c_str(), &err, contents.data(), static_cast<int>(contents.size()));
	if (doc == nullptr) {
		if (problem != nullptr)
			*problem = name + (err.line > 0 ? ", line " + std::to_string(err.line) : "") + ": " + err.message;
		return file;
	}

	if (xmlNode *root = xmlDocGetRootElement(doc)) {
		for (xmlNode *c = root->children; c; c = c->next) {
			if (c->type == XML_ELEMENT_NODE &&
					strcmp(reinterpret_cast<const char *>(c->name), "menu") == 0)
				parse_menu_node(c, file);
		}
	}
	xmlFreeDoc(doc);
	/* A bare <menu id="..."/> shows the label of the menu it refers to. */
	for (Menu &menu : file.menus)
		for (MenuItem &item : menu.items)
			if (item.kind == MenuItem::Kind::Submenu && item.label.empty())
				if (const Menu *target = file.find(item.submenu_id))
					item.label = target->label;
	return file;
}

MenuFile parse_pipe_menu(std::string_view contents, const std::string &id,
		const std::string &label) {
	MenuFile file;
	xmlDoc *doc = xmlReadMemory(contents.data(), static_cast<int>(contents.size()),
			"pipe-menu", nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR |
			XML_PARSE_NOWARNING);
	if (doc == nullptr)
		return file;
	if (xmlNode *root = xmlDocGetRootElement(doc)) {
		Menu menu;
		menu.id = id;
		menu.label = label;
		parse_menu_children(root, menu, file);
		file.menus.push_back(std::move(menu));
	}
	xmlFreeDoc(doc);
	return file;
}

}  // namespace wb
