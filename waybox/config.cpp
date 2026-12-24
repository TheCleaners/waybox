#include <format>
#include <memory>
#include <algorithm>
#include <ranges>
#include <string_view>
#include <filesystem>
#include <fstream>
#include <new>
#include <cstdlib>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include <pwd.h>
#include <unistd.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include "waybox/icon_loader.hpp"
#include "waybox/parse.hpp"
#include "waybox/xml_ptr.hpp"
#include "waybox/numbers.hpp"
#include "waybox/geometry.hpp"
#include "waybox/app_rule_xml.hpp"
#include "waybox/font_spec.hpp"
#include "waybox/stall.hpp"
#include "config.h"
#include "waybox/action_xml.hpp"
#include "waybox/modifier_names.hpp"
#include "waybox/xml_strict.hpp"
#include "waybox/contains.hpp"

/* The modifier bits are written out in modifier_names.hpp, which needs no
 * wlroots; they agree with it. */
static_assert(static_cast<uint32_t>(wb::Modifier::Shift) == WLR_MODIFIER_SHIFT);
static_assert(static_cast<uint32_t>(wb::Modifier::Caps) == WLR_MODIFIER_CAPS);
static_assert(static_cast<uint32_t>(wb::Modifier::Ctrl) == WLR_MODIFIER_CTRL);
static_assert(static_cast<uint32_t>(wb::Modifier::Alt) == WLR_MODIFIER_ALT);
static_assert(static_cast<uint32_t>(wb::Modifier::Mod2) == WLR_MODIFIER_MOD2);
static_assert(static_cast<uint32_t>(wb::Modifier::Mod3) == WLR_MODIFIER_MOD3);
static_assert(static_cast<uint32_t>(wb::Modifier::Logo) == WLR_MODIFIER_LOGO);
static_assert(static_cast<uint32_t>(wb::Modifier::Mod5) == WLR_MODIFIER_MOD5);

namespace fs = std::filesystem;

/* Build the ordered list of candidate config files, most-preferred first:
 * the user's config (honoring $XDG_CONFIG_HOME, else $HOME/.config or the
 * password database) followed by the installed system default. */
static std::vector<fs::path> rc_file_candidates() {
	std::vector<fs::path> candidates;

	if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && xdg[0] != '\0') {
		candidates.push_back(fs::path(xdg) / "waybox" / "rc.xml");
	} else {
		const char *home = getenv("HOME");
		if (!home || home[0] == '\0') {
			struct passwd *pw = getpwuid(getuid());
			home = pw ? pw->pw_dir : nullptr;
		}
		if (home && home[0] != '\0')
			candidates.push_back(fs::path(home) / ".config" / "waybox" / "rc.xml");
	}

#ifdef WB_SYSCONFDIR
	candidates.push_back(fs::path(WB_SYSCONFDIR) / "xdg" / "waybox" / "rc.xml");
#endif

	return candidates;
}

/* Resolve the config file to load: the first candidate that exists on disk,
 * or the most-preferred candidate so the caller can report a meaningful path
 * if none exists. Returns an empty path only when no candidate could be
 * constructed at all. */
static fs::path default_rc_file() {
	std::vector<fs::path> candidates = rc_file_candidates();

	std::error_code ec;
	for (const fs::path &path : candidates) {
		if (fs::exists(path, ec))
			return path;
	}

	return candidates.empty() ? fs::path{} : candidates.front();
}

/* Candidate menu.xml paths, mirroring rc.xml: $WB_MENU_XML wins, then the
 * user's config dir, then the installed system default. */
static std::vector<fs::path> menu_file_candidates() {
	std::vector<fs::path> candidates;

	if (const char *env = getenv("WB_MENU_XML"); env && env[0] != '\0')
		candidates.push_back(fs::path(env));

	if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && xdg[0] != '\0') {
		candidates.push_back(fs::path(xdg) / "waybox" / "menu.xml");
	} else {
		const char *home = getenv("HOME");
		if (!home || home[0] == '\0') {
			struct passwd *pw = getpwuid(getuid());
			home = pw ? pw->pw_dir : nullptr;
		}
		if (home && home[0] != '\0')
			candidates.push_back(fs::path(home) / ".config" / "waybox" / "menu.xml");
	}

#ifdef WB_SYSCONFDIR
	candidates.push_back(fs::path(WB_SYSCONFDIR) / "xdg" / "waybox" / "menu.xml");
#endif

	return candidates;
}

/* The first menu.xml that exists. One with an XML error is refused, never
 * half-read: `problem` says where, and with `next` the one after it (the
 * system's) is read instead. */
static wb::MenuFile load_menu_file(std::string *problem, bool next) {
	std::error_code ec;
	for (const fs::path &path : menu_file_candidates()) {
		if (!fs::exists(path, ec))
			continue;
		std::ifstream in(path, std::ios::binary);
		if (!in)
			continue;
		std::ostringstream buf;
		buf << in.rdbuf();
		if (buf.view().empty())
			return {};  /* (empty: no menus) */
		std::string error;
		wb::MenuFile menus = wb::parse_menu_xml(buf.view(), &error, path.string());
		if (error.empty()) {
			wlr_log(WLR_INFO, "Using menu file %s", path.c_str());
			return menus;
		}
		if (problem->empty())
			*problem = error;
		if (!next)
			break;
	}
	return {};
}

namespace {

using XPathResult = wb::xml::XPathResult;
using XPathContext = wb::xml::XPathContext;
using XmlDoc = wb::xml::Doc;

XPathResult eval(const char *expr, xmlXPathContextPtr ctxt) {
	return XPathResult(xmlXPathEvalExpression(reinterpret_cast<const xmlChar *>(expr), ctxt));
}


}  // namespace

/* The text of the first node `expr` matches, or nothing. */
static std::optional<std::string> parse_xpath_expr(const char *expr, xmlXPathContextPtr ctxt) {
	XPathResult object = eval(expr, ctxt);
	if (!object) {
		wlr_log(WLR_INFO, "%s: %s", _("Unable to evaluate expression"), expr);
		return std::nullopt;
	}
	if (object->nodesetval == nullptr || object->nodesetval->nodeNr == 0)
		return std::nullopt;
	return wb::xml::text(object->nodesetval->nodeTab[0]);
}

/* Whether `expr` matches anything. */
static bool xpath_exists(const char *expr, xmlXPathContextPtr ctxt) {
	XPathResult object = eval(expr, ctxt);
	bool found = object != nullptr && object->nodesetval != nullptr &&
			object->nodesetval->nodeNr > 0;
	return found;
}

static const char *get_attribute(xmlNode *node, const char *attr_name) {
	xmlAttr *attr = node->properties;
	while (attr && strcmp(reinterpret_cast<const char *>(attr->name), attr_name) != 0)
		attr = attr->next;
	return (attr && attr->children) ? reinterpret_cast<const char *>(attr->children->content) : "";
}

/* Parse a "key" attribute like "W-S-M" into a keysym + modifier mask, matching
 * Openbox's syntax: the last word is the key, the ones before it modifiers.
 * `sym` is 0 if the key or a modifier isn't one Waybox knows. */
void wb_parse_key_combo(const char *spec, uint32_t *sym, uint32_t *modifiers) {
	*sym = 0;
	*modifiers = 0;
	if (spec == nullptr)
		return;
	std::string_view key;
	for (auto part : std::string_view(spec) | std::views::split('-')) {
		std::string_view word(part.begin(), part.end());
		if (word.empty())
			continue;  /* ("W--a": as strtok read it) */
		if (!key.empty()) {
			/* (the word before wasn't the last: a modifier, or this is no
			 * binding: never the bare key) */
			auto m = wb::modifier_from_name(key);
			if (!m) {
				*modifiers = 0;
				return;
			}
			*modifiers |= static_cast<uint32_t>(*m);
		}
		key = word;
	}
	*sym = xkb_keysym_from_name(std::string(key).c_str(), XKB_KEYSYM_NO_FLAGS);
}

/* The space-separated words of an attribute ("W-a W-b", "Left Middle",
 * "Frame Client"): Openbox reads each as an alternative. */
static std::vector<std::string> attr_words(xmlNode *node, const char *name) {
	std::vector<std::string> out;
	const char *v = get_attribute(node, name);
	std::istringstream in(v != nullptr ? v : "");
	for (std::string w; in >> w;)
		out.push_back(w);
	return out;
}

/* Recursively parse a <keybind>: its chord, its direct <action> children, and
 * any nested <keybind> children (a key chain). Nested keybinds are NOT walked
 * for actions of their own here -- those belong to the child node. Several
 * keys in key="W-a W-b" (as Openbox): one binding each, the same actions
 * and chain under each. */
static std::vector<wb::KeyBinding> parse_keybind(xmlNode *node) {
	wb::KeyBinding binding;
	if (const char *r = get_attribute(node, "repeat"))
		binding.repeat = strcasecmp(r, "yes") == 0 || strcasecmp(r, "true") == 0 ||
				strcasecmp(r, "on") == 0 || strcmp(r, "1") == 0;

	for (xmlNode *child = node->children; child; child = child->next) {
		if (child->type != XML_ELEMENT_NODE)
			continue;
		if (wb::xml::is_element(child, "keybind")) {
			for (wb::KeyBinding &k : parse_keybind(child))
				binding.children.push_back(std::move(k));
		} else if (wb::xml::is_element(child, "action")) {
			if (auto action = wb::parse_action_xml(child))
				binding.actions.push_back(std::move(*action));
		}
	}
	std::vector<wb::KeyBinding> out;
	for (const std::string &key : attr_words(node, "key")) {
		wb::KeyBinding k = binding;
		wb_parse_key_combo(key.c_str(), &k.sym, &k.modifiers);
		if (k.sym == 0) {
			wb::warn_xml(node, "key \"" + key + "\": not a key, or not a modifier: not bound");
			continue;
		}
		out.push_back(std::move(k));
	}
	return out;
}

static bool parse_key_bindings(struct wb_config *config, xmlXPathContextPtr ctxt) {
	/* Only top-level keybinds (direct children of <keyboard>); nested ones are
	 * reached recursively by parse_keybind(). */
	XPathResult object = eval("//ob:keyboard/ob:keybind", ctxt);
	if (!object) {
		wlr_log(WLR_INFO, "%s", _("Unable to evaluate expression"));
		return false;
	}
	if (!object->nodesetval) {
		wlr_log(WLR_INFO, "%s", _("No nodeset"));
		return false;
	}

	for (int i = 0; i < object->nodesetval->nodeNr; i++) {
		xmlNode *node = object->nodesetval->nodeTab[i];
		if (node != nullptr)
			for (wb::KeyBinding &k : parse_keybind(node))
				config->key_bindings.push_back(std::move(k));
	}
	return true;
}

/* Parse the <mouse> section: <context name="..."> blocks each containing
 * <mousebind button="..." action="Press|Release|Click|...">action(s). */
static void parse_mouse_bindings(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:mouse/ob:context", ctxt);
	if (!object)
		return;
	if (object->nodesetval) {
		for (int i = 0; i < object->nodesetval->nodeNr; i++) {
			xmlNode *ctx_node = object->nodesetval->nodeTab[i];
			if (ctx_node == nullptr)
				continue;
			/* name="Frame Client", button="Left Middle": each an
			 * alternative (as Openbox); an unknown one skipped, the rest
			 * kept. */
			for (const std::string &name : attr_words(ctx_node, "name")) {
				std::optional<wb::MouseContext> context = wb::mouse_context_from_name(name);
				if (!context) {
					wb::warn_xml(ctx_node, "no place \"" + name + "\" to click: ignored");
					continue;
				}
				for (xmlNode *mb = ctx_node->children; mb; mb = mb->next) {
					if (mb->type != XML_ELEMENT_NODE ||
							!wb::xml::is_element(mb, "mousebind"))
						continue;
					std::optional<wb::MouseEvent> event = wb::mouse_event_from_name(
							get_attribute(mb, "action"));
					if (!event) {
						wb::warn_xml(mb, std::string("no mouse action \"") +
								get_attribute(mb, "action") + "\": ignored");
						continue;
					}
					std::vector<wb::Action> actions;
					wb::collect_actions_xml(mb->children, actions, true);
					if (actions.empty())
						continue;
					for (const std::string &b : attr_words(mb, "button")) {
						std::optional<wb::MouseButtonSpec> button = wb::parse_mouse_button(b.c_str());
						if (!button) {
							wb::warn_xml(mb, "button \"" + b + "\": not a button, or not a modifier: not bound");
							continue;
						}
						wb::MouseBinding binding;
						binding.context = *context;
						binding.event = *event;
						binding.button = button->button;
						binding.modifiers = button->modifiers;
						binding.actions = actions;
						config->mouse_bindings.push_back(std::move(binding));
					}
				}
			}
		}
	}
}

/* The text of a named child element, or nullptr. */
static const char *child_text(xmlNode *parent, const char *name) {
	for (xmlNode *c = parent->children; c; c = c->next) {
		if (wb::xml::is_element(c, name) &&
				c->children && c->children->content)
			return reinterpret_cast<const char *>(c->children->content);
	}
	return nullptr;
}

/* The first named child element node, or nullptr. */
static xmlNode *child_node(xmlNode *parent, const char *name) {
	for (xmlNode *c = parent->children; c; c = c->next) {
		if (wb::xml::is_element(c, name))
			return c;
	}
	return nullptr;
}

/* Parse <applications><application class= name= title=> with per-app override
 * children (maximized/fullscreen/iconic/focus/position/size). */
static void parse_app_rules(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:applications/ob:application", ctxt);
	if (!object)
		return;
	if (object->nodesetval) {
		for (int i = 0; i < object->nodesetval->nodeNr; i++) {
			xmlNode *app = object->nodesetval->nodeTab[i];
			if (app == nullptr)
				continue;

			/* The reader wbconf's editor shares: one meaning for both. */
			wb::AppRule rule = wb::read_app_rule(app).rule;
			if (std::string err = wb::app_rule_pattern_error(rule); !err.empty())
				wlr_log(WLR_ERROR, "rc.xml: window rule %zu: a pattern isn't a regular "
						"expression (%s): the rule never matches",
						config->app_rules.size() + 1, err.c_str());
			config->app_rules.push_back(std::move(rule));
		}
	}
}

/* Parse <desktops><number>N</number><names><name>...</name></names>
 * </desktops> (Openbox's syntax; layout options are not supported). */
static void parse_desktops(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:desktops", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (const char *n = child_text(node, "number"))
			config->desktops.number =
					wb::parse_desktop_count(n, config->desktops.number);
		if (const char *p = child_text(node, "perMonitor"))
			config->desktops.per_monitor = strcasecmp(p, "yes") == 0 ||
					strcasecmp(p, "true") == 0 || strcmp(p, "1") == 0;
		if (const char *t = child_text(node, "popupTime"))
			config->desktops.popup_time_ms =
					wb::parse_popup_time(t, config->desktops.popup_time_ms);
		if (xmlNode *names = child_node(node, "names")) {
			for (xmlNode *c = names->children; c; c = c->next) {
				if (!wb::xml::is_element(c, "name"))
					continue;
				config->desktops.names.emplace_back(wb::xml::text(c).value_or(""));
			}
		}
	}
}

/* Parse the waybox extension block <waybox><menu submenuOpen="hover|click"
 * hoverDelay="ms" wrap="yes|no"/></waybox>. Openbox ignores unknown elements,
 * so this is forward/backward compatible. */
static void parse_menu_behavior(struct wb_config *config,
		xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:menu", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (node != nullptr) {
			if (const char *v = get_attribute(node, "submenuOpen"))
				if (auto m = wb::submenu_open_from_name(v))
					config->menu_behavior.submenu_open = *m;
			if (const char *v = get_attribute(node, "hoverDelay"))
				if (auto n = wb::leading_number<int>(v); n && *n >= 0)
					config->menu_behavior.submenu_delay_ms = *n;
			if (auto w = wb::parse<bool>(get_attribute(node, "wrap")))
				config->menu_behavior.wrap = *w;
			if (auto si = wb::parse<bool>(get_attribute(node, "icons")))
				config->menu_behavior.show_icons = *si;
			config->menu_source = wb::menu_source_from_config(
					get_attribute(node, "source"));
		}
	}
}

/* Parse <waybox><switcher order="mru|stacking|spatial" osd="yes|no"
 * wrap="yes|no"/></waybox>: the interactive Alt+Tab task switcher options. */
static void parse_switcher_behavior(struct wb_config *config,
		xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:switcher", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (node != nullptr) {
			if (const char *v = get_attribute(node, "order"))
				if (auto o = wb::switcher_order_from_name(v))
					config->switcher_behavior.order = *o;
			if (auto osd = wb::parse<bool>(get_attribute(node, "osd")))
				config->switcher_behavior.show_on_hold = *osd;
			if (auto w = wb::parse<bool>(get_attribute(node, "wrap")))
				config->switcher_behavior.wrap = *w;
			if (auto i = wb::parse<bool>(get_attribute(node, "icons")))
				config->switcher_behavior.show_icons = *i;
			if (auto c = wb::parse<bool>(get_attribute(node, "close")))
				config->switcher_behavior.close = *c;
			if (const char *k = get_attribute(node, "closeKey"))
				config->switcher_behavior.close_key = k;
			if (const char *k = get_attribute(node, "killKey"))
				config->switcher_behavior.kill_key = k;
		}
	}
}

/* Parse <waybox><virtualInput allow="unlocked|always|never"/></waybox>. */
static void parse_virtual_input(struct wb_config *config,
		xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:virtualInput", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		const char *v = node ? get_attribute(node, "allow") : nullptr;
		if (v == nullptr || strcmp(v, "unlocked") == 0)
			config->virtual_input = wb_config::VirtualInput::Unlocked;
		else if (strcmp(v, "always") == 0)
			config->virtual_input = wb_config::VirtualInput::Always;
		else if (strcmp(v, "never") == 0)
			config->virtual_input = wb_config::VirtualInput::Never;
		else
			wlr_log(WLR_ERROR, "%s: %s", _("Unknown virtualInput allow value"), v);
	}
}

/* Parse <waybox><xwayland enabled="yes|no"/>. */
static void parse_xwayland(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:xwayland", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (node != nullptr) {
			if (auto v = wb::parse<bool>(get_attribute(node, "enabled")))
				config->xwayland = *v;
		}
	}
}

/* Parse <waybox><hdr outputs="NAME NAME..."/> (spaces or commas). */
static void parse_hdr(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:hdr", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		std::string list = node ? get_attribute(node, "outputs") : "";
		for (char &c : list)
			if (c == ',')
				c = ' ';
		std::istringstream in(list);
		std::string name;
		while (in >> name)
			config->hdr_outputs.push_back(name);
	}
}

/* Parse <waybox><outputs><output .../>...</outputs>. Bad values are logged
 * and ignored; the rest of the rule still applies. */
static void parse_outputs(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:outputs/ob:output", ctxt);
	if (!object)
		return;
	for (int i = 0; object->nodesetval && i < object->nodesetval->nodeNr; i++) {
		xmlNode *node = object->nodesetval->nodeTab[i];
		auto attr = [node](const char *name) -> std::string {
			return wb::xml::attr(node, name).value_or("");
		};
		auto bad = [](const char *what, const std::string &value) {
			wlr_log(WLR_ERROR, "%s %s=\"%s\"", _("Ignoring the output setting"),
					what, value.c_str());
		};
		wb::OutputRule rule;
		rule.match = {attr("name"), attr("make"), attr("model"), attr("serial")};
		if (std::string v = attr("enabled"); !v.empty()) {
			if (auto b = wb::parse<bool>(v.c_str())) rule.enabled = *b; else bad("enabled", v);
		}
		if (std::string v = attr("mode"); !v.empty() &&
				!wb::parse_mode(v, rule.width, rule.height, rule.refresh))
			bad("mode", v);
		if (std::string v = attr("scale"); !v.empty()) {
			auto s = wb::parse_number<double>(v);
			if (!s || !(*s >= 0.25 && *s <= 10)) bad("scale", v);
			else rule.scale = *s;
		}
		if (std::string v = attr("position"); !v.empty()) {
			int x, y;
			if (wb::parse_position(v, x, y)) { rule.x = x; rule.y = y; } else bad("position", v);
		}
		if (std::string v = attr("transform"); !v.empty()) {
			if (auto t = wb::parse_transform(v)) rule.transform = *t; else bad("transform", v);
		}
		if (std::string v = attr("adaptiveSync"); !v.empty()) {
			if (auto b = wb::parse<bool>(v.c_str())) rule.adaptive_sync = *b; else bad("adaptiveSync", v);
		}
		const wb::OutputIdentity &m = rule.match;
		if (m.name.empty() && m.make.empty() && m.model.empty() && m.serial.empty())
			wlr_log(WLR_ERROR, "%s", _("An <output> needs name, make, model or serial; ignored"));
		else
			config->output_rules.push_back(rule);
	}
}

/* Parse <waybox><edgeTiling enabled="yes|no" range="N"/>. */
static void parse_edge_tiling(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:edgeTiling", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (node != nullptr) {
			if (auto v = wb::parse<bool>(get_attribute(node, "enabled")))
				config->edge_tiling.enabled = *v;
			if (auto r = wb::leading_number<int>(get_attribute(node, "range")); r && *r >= 0)
				config->edge_tiling.range = *r;
		}
	}
}

/* Parse <waybox><sessionRestore enabled="yes|no"/>. */
static void parse_session_restore(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:sessionRestore", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (node != nullptr)
			if (auto v = wb::parse<bool>(get_attribute(node, "enabled")))
				config->session_restore = *v;
	}
}

/* Parse <waybox><startup><program ...>command</program></startup>. */
static void parse_startup(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:startup/ob:program", ctxt);
	if (!object)
		return;
	for (int i = 0; object->nodesetval && i < object->nodesetval->nodeNr; i++) {
		xmlNode *node = object->nodesetval->nodeTab[i];
		std::string command = wb::xml::text(node).value_or("");
		size_t b = command.find_first_not_of(" \t\r\n");
		command = b == std::string::npos ? ""
			: command.substr(b, command.find_last_not_of(" \t\r\n") - b + 1);
		wb::StartupProgram p;
		p.command = command;
		p.name = wb::startup_name(get_attribute(node, "name"), command);
		if (auto v = wb::parse<bool>(get_attribute(node, "enabled")))
			p.enabled = *v;
		if (auto v = wb::parse<bool>(get_attribute(node, "restart")))
			p.restart = *v;
		if (p.command.empty()) {
			wlr_log(WLR_ERROR, "%s", _("Ignoring a startup program with no command"));
			continue;
		}
		config->startup.push_back(std::move(p));
	}
}

/* Parse <waybox><inputMethod command="..."><env name= value=/></inputMethod>. */
static void parse_input_method(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:inputMethod", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		config->input_method = get_attribute(node, "command");
		for (xmlNode *c = node->children; c != nullptr; c = c->next) {
			if (!wb::xml::is_element(c, "env"))
				continue;
			std::string name = get_attribute(c, "name");
			bool ok = !name.empty() && !wb::contains(name, '=');
			if (ok)
				config->input_method_env.emplace_back(name,
						get_attribute(c, "value"));
			else
				wlr_log(WLR_ERROR, "%s \"%s\"", _("Ignoring the input method variable"),
						name.c_str());
		}
	}
}

/* Parse <waybox><activation focus="smart|always|never"/>. */
static void parse_activation(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:activation", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		const char *v = get_attribute(object->nodesetval->nodeTab[0], "focus");
		if (v != nullptr) {
			std::string f = v;
			if (f == "always")
				config->activation = wb_config::Activation::Always;
			else if (f == "never")
				config->activation = wb_config::Activation::Never;
			else
				config->activation = wb_config::Activation::Smart;
		}
	}
}

/* Parse <waybox><ipc enabled="yes|no"/> (on unless "no"). */
static void parse_ipc(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:ipc", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		if (auto v = wb::parse<bool>(get_attribute(
				object->nodesetval->nodeTab[0], "enabled")))
			config->ipc_enabled = *v;
	}
}

/* Parse <waybox><shortcutsInhibit allow="yes|no"/>. */
static void parse_shortcuts_inhibit(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:shortcutsInhibit", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		if (auto v = wb::parse<bool>(get_attribute(
				object->nodesetval->nodeTab[0], "allow")))
			config->allow_shortcuts_inhibit = *v;
	}
}

/* Parse <waybox><cursor theme= size=/>. */
static void parse_cursor(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:cursor", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *n = object->nodesetval->nodeTab[0];
		std::string theme = get_attribute(n, "theme");
		/* A theme is a folder's name: no path in it. */
		if (wb::contains(theme, '/') || theme == "." || theme == "..")
			wlr_log(WLR_ERROR, "Ignoring the cursor theme \"%s\"", theme.c_str());
		else
			config->cursor_theme = theme;
		std::string size = get_attribute(n, "size");
		if (!size.empty()) {
			auto v = wb::parse_number<int>(size);
			if (!v || *v < 8 || *v > 512)
				wlr_log(WLR_ERROR, "Ignoring the cursor size \"%s\" (8 to 512)", size.c_str());
			else
				config->cursor_size = *v;
		}
	}
}

/* Parse <waybox><bell flash= color= duration= count= width= command=/>. */
static void parse_bell(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:bell", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *n = object->nodesetval->nodeTab[0];
		auto a = [n](const char *k) { return std::string(get_attribute(n, k)); };
		std::vector<std::string> problems;
		config->bell_style = wb::parse_bell_style(a("flash"), a("color"), a("duration"),
				a("count"), a("width"), &problems);
		for (const std::string &p : problems)
			wlr_log(WLR_ERROR, "Ignoring the bell setting %s", p.c_str());
		config->bell_command = a("command");
	}
}

/* Parse <waybox><osd position= opacity= cornerRadius= bg= text= border=/>. */
static void parse_osd(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:osd", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *n = object->nodesetval->nodeTab[0];
		auto a = [n](const char *k) { return std::string(get_attribute(n, k)); };
		std::vector<std::string> problems;
		config->osd = wb::parse_osd_config(a("position"), a("opacity"), a("cornerRadius"),
				a("bg"), a("text"), a("border"), &problems);
		for (const std::string &p : problems)
			wlr_log(WLR_ERROR, "Ignoring the on-screen display setting %s", p.c_str());
	}
}

/* Parse <waybox><scripts budget="ms"><script>path</script>.. */
static void parse_scripts(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:scripts", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *n = object->nodesetval->nodeTab[0];
		if (auto budget = wb::leading_number<int>(get_attribute(n, "budget")); budget && *budget > 0)
			config->script_budget_ms = std::min(*budget, 1000);
		for (xmlNode *c = n->children; c != nullptr; c = c->next) {
			if (!wb::xml::is_element(c, "script"))
				continue;
			if (auto text = wb::xml::text(c)) {
				std::string path = std::move(*text);
				while (!path.empty() && isspace(static_cast<unsigned char>(path.back())))
					path.pop_back();
				while (!path.empty() && isspace(static_cast<unsigned char>(path.front())))
					path.erase(0, 1);
				if (!path.empty())
					config->scripts.push_back(path);
			}
		}
	}
}

/* Parse <waybox><tearing allow="yes|no"/>. */
static void parse_tearing(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:tearing", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		if (auto v = wb::parse<bool>(get_attribute(
				object->nodesetval->nodeTab[0], "allow")))
			config->allow_tearing = *v;
	}
}

/* Parse <waybox><idle screenOff="seconds"/>. */
static void parse_idle(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:idle", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		const char *v = get_attribute(object->nodesetval->nodeTab[0],
				"screenOff");
		if (auto secs = wb::parse_number<int>(v); secs && *secs >= 0 && *secs <= 24 * 3600)
			config->idle_screen_off_s = *secs;
		else if (v[0] != '\0')
			wlr_log(WLR_ERROR, "%s screenOff=\"%s\"", _("Ignoring the idle setting"), v);
	}
}

/* Parse <waybox><titlebar paddingY="N" buttonSize="N" resizeGrab="N"/></waybox>:
 * server-side-decoration sizing. Each attribute is optional; an absent value
 * leaves the field at -1 ("unset"), and frame_metrics() picks a default. */
static void parse_titlebar(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:waybox/ob:titlebar", ctxt);
	if (!object)
		return;
	if (object->nodesetval && object->nodesetval->nodeNr > 0) {
		xmlNode *node = object->nodesetval->nodeTab[0];
		if (node != nullptr) {
			/* (each read as Openbox reads a number; no digits keeps the default) */
			auto whole = [&](const char *name) {
				return wb::leading_number<int>(get_attribute(node, name));
			};
			if (auto v = whole("paddingY"))
				config->titlebar.pad_y = *v;
			if (auto v = whole("buttonSize"))
				config->titlebar.button_size = *v;
			if (auto v = whole("resizeGrab"))
				config->titlebar.resize_grab = *v;
		}
	}
}

/* Parse Openbox font configuration: <theme><font place="...">[<name>, <size>,
 * <weight>bold</weight>]</font></theme>. Each place maps to a Theme font field;
 * fonts live in rc.xml (not themerc), so this runs after the theme is loaded. */
static void parse_fonts(struct wb_config *config, xmlXPathContextPtr ctxt) {
	XPathResult object = eval("//ob:theme/ob:font", ctxt);
	if (!object)
		return;
	if (object->nodesetval) {
		for (int i = 0; i < object->nodesetval->nodeNr; i++) {
			xmlNode *node = object->nodesetval->nodeTab[i];
			if (node == nullptr)
				continue;
			const char *place = get_attribute(node, "place");
			if (place == nullptr)
				continue;
			auto fp = wb::font_place_from_name(place);
			if (!fp)
				continue;
			wb::FontSpec *target = nullptr;
			switch (*fp) {
			case wb::FontPlace::ActiveWindow:
				target = &config->theme.font_active_title; break;
			case wb::FontPlace::InactiveWindow:
				target = &config->theme.font_inactive_title; break;
			case wb::FontPlace::MenuHeader:
				target = &config->theme.font_menu_header; break;
			case wb::FontPlace::MenuItem:
				target = &config->theme.font_menu_item; break;
			case wb::FontPlace::OnScreenDisplay:
				target = &config->theme.font_osd; break;
			}
			if (target == nullptr)
				continue;
			for (xmlNode *c = node->children; c != nullptr; c = c->next) {
				if (c->type != XML_ELEMENT_NODE)
					continue;
				std::string content = wb::xml::text(c).value_or("");
				const char *v = content.c_str();
				if (wb::xml::is_element(c, "name") &&
						v[0] != '\0') {
					target->family = v;
				} else if (wb::xml::is_element(c, "size") &&
						v[0] != '\0') {
					if (auto pt = wb::leading_number<int>(v); pt && *pt > 0)
						target->size_pt = *pt;
				} else if (wb::xml::is_element(c, "weight")) {
					/* Openbox's bold or normal; Waybox also takes the
					 * other weights' names (semibold, light) or a number. */
					int w = wb::font::weight_named(v);
					target->weight = w > 0 ? w : 400;
				} else if (wb::xml::is_element(c, "slant")) {
					target->italic = g_ascii_strcasecmp(v, "italic") == 0 ||
							g_ascii_strcasecmp(v, "oblique") == 0;
				} else if (wb::xml::is_element(c, "width")) {
					/* Waybox's own (Openbox has none): condensed, expanded... */
					int w = wb::font::width_named(v);
					target->width = w > 0 ? w : 100;
				}
			}
		}
	}
}

/* The rc.xml to read: --config-file, else $WB_RC_XML (which the session
 * script sets), else the first that exists of the user's and the system's. */
static fs::path chosen_rc_file(struct wb_server *server) {
	if (server->config_file != nullptr)
		return server->config_file;
	if (const char *env = getenv("WB_RC_XML"); env && env[0] != '\0')
		return env;
	return default_rc_file();
}

/* Read one rc.xml into a new config. A file with any XML error is refused
 * (nullptr, with `problem` saying where), never half-read. */
/* With `contents`, that document instead of the file (named rc_file). */
static struct wb_config *load_config_file(const fs::path &rc_file, std::string *problem,
		const std::string *contents = nullptr) {
	wb::set_xml_warning([](const std::string &text) { wlr_log(WLR_ERROR, "%s", text.c_str()); });
	/* (owned here until it's handed over, whatever path leaves first) */
	auto config = std::make_unique<wb_config>();
	const std::string rc_file_str = rc_file.string();
	wb::XmlError err;
	XmlDoc doc(contents != nullptr
		? wb::read_xml_strict(rc_file_str.c_str(), &err, contents->c_str(),
				static_cast<int>(contents->size()))
		: wb::read_xml_strict(rc_file_str.c_str(), &err));
	if (!doc) {
		if (problem != nullptr) {
			std::string line = err.line > 0 ? std::format(", {} {}", _("line"), err.line) : "";
			*problem = rc_file_str + line + ": " + err.message;
		}
		return nullptr;
	}
	wlr_log(WLR_INFO, "Using config file %s", rc_file_str.c_str());
	setenv("WAYBOX_CONFIG_FILE", rc_file_str.c_str(), true);
	XPathContext context(xmlXPathNewContext(doc.get()));
	xmlXPathContextPtr ctxt = context.get();
	if (ctxt == nullptr) {
		if (problem != nullptr)
			*problem = _("Couldn't create new context!");
		return nullptr;
	}
	if (xmlXPathRegisterNs(ctxt, wb::xml::xc("ob"), wb::xml::xc("http://openbox.org/3.4/rc")) != 0) {
		wlr_log(WLR_INFO, "%s", _("Couldn't register the namespace"));
	}

	config->keyboard_layout.use_config = xpath_exists("//ob:keyboard//ob:xkb", ctxt);
	if (config->keyboard_layout.use_config) {
		config->keyboard_layout.layout = parse_xpath_expr("//ob:keyboard//ob:xkb//ob:layout", ctxt);
		config->keyboard_layout.model = parse_xpath_expr("//ob:keyboard//ob:xkb//ob:model", ctxt);
		config->keyboard_layout.options = parse_xpath_expr("//ob:keyboard//ob:xkb//ob:options", ctxt);
		config->keyboard_layout.rules = parse_xpath_expr("//ob:keyboard//ob:xkb//ob:rules", ctxt);
		config->keyboard_layout.variant = parse_xpath_expr("//ob:keyboard//ob:xkb//ob:variant", ctxt);
	}

	config->libinput_config.use_config = xpath_exists("//ob:mouse//ob:libinput", ctxt);
	if (config->libinput_config.use_config) {
		config->libinput_config.accel_profile = parse_xpath_expr("//ob:mouse//ob:libinput/ob:accelProfile", ctxt);
		config->libinput_config.accel_speed = parse_xpath_expr("//ob:mouse//ob:libinput/ob:accelSpeed", ctxt);
		config->libinput_config.calibration_matrix = parse_xpath_expr("//ob:mouse//ob:libinput/ob:calibrationMatrix", ctxt);
		config->libinput_config.click_method = parse_xpath_expr("//ob:mouse//ob:libinput/ob:clickMethod", ctxt);
		config->libinput_config.dwt = parse_xpath_expr("//ob:mouse//ob:libinput/ob:disableWhileTyping", ctxt);
		config->libinput_config.dwtp = parse_xpath_expr("//ob:mouse//ob:libinput/ob:disableWhileTrackpointing", ctxt);
		config->libinput_config.left_handed = parse_xpath_expr("//ob:mouse//ob:libinput/ob:leftHanded", ctxt);
		config->libinput_config.middle_emulation = parse_xpath_expr("//ob:mouse//ob:libinput/ob:middleEmulation", ctxt);
		config->libinput_config.natural_scroll = parse_xpath_expr("//ob:mouse//ob:libinput/ob:naturalScroll", ctxt);
		config->libinput_config.scroll_button = parse_xpath_expr("//ob:mouse//ob:libinput/ob:scrollButton", ctxt);
		config->libinput_config.scroll_button_lock = parse_xpath_expr("//ob:mouse//ob:libinput/ob:scrollButtonLock", ctxt);
		config->libinput_config.scroll_method = parse_xpath_expr("//ob:mouse//ob:libinput/ob:scrollMethod", ctxt);
		config->libinput_config.tap = parse_xpath_expr("//ob:mouse//ob:libinput/ob:tap", ctxt);
		config->libinput_config.tap_button_map = parse_xpath_expr("//ob:mouse//ob:libinput/ob:tapButtonMap", ctxt);
		config->libinput_config.tap_drag = parse_xpath_expr("//ob:mouse//ob:libinput/ob:tapDrag", ctxt);
		config->libinput_config.tap_drag_lock = parse_xpath_expr("//ob:mouse//ob:libinput/ob:tapDragLock", ctxt);
	}

	if (!parse_key_bindings(config.get(), ctxt)) {
		if (problem != nullptr)
			*problem = rc_file_str + ": " + _("could not read the key bindings");
		return nullptr;
	}
	parse_mouse_bindings(config.get(), ctxt);
	parse_app_rules(config.get(), ctxt);
	/* Built in, after rc.xml's (first match wins: a rule of the user's for
	 * it goes first): the location agent's card above the windows, in
	 * the middle of the monitor in use, not taking the keyboard from what's
	 * being typed (a click or Tab reaches it). */
	{
		wb::AppRule card;
		card.class_pattern = "org.waybox.LocationAgent";
		card.focus = false;
		card.layer = 1;
		card.x_spec = "center";
		card.y_spec = "center";
		card.monitor = "active";
		config->app_rules.push_back(std::move(card));
	}
	parse_desktops(config.get(), ctxt);

	if (auto policy = parse_xpath_expr("//ob:placement/ob:policy", ctxt)) {
		if (auto parsed = wb::placement_policy_from_name(*policy))
			config->placement_policy = *parsed;
	}

	/* Whole pixels, 0 to 10000; anything else is 0 (and said). */
	auto margin = [ctxt](const char *expr, const char *side) {
		auto text = parse_xpath_expr(expr, ctxt);
		if (!text)
			return 0;
		std::optional<int> v = wb::parse_margin(*text);
		if (!v)
			wlr_log(WLR_ERROR, "rc.xml: <margins><%s>%s</%s> isn't 0 to %d pixels; 0 is used",
					side, text->c_str(), side, wb::kMaxMargin);
		return v.value_or(0);
	};
	config->margins.bottom = margin("//ob:margins/ob:bottom", "bottom");
	config->margins.left = margin("//ob:margins/ob:left", "left");
	config->margins.right = margin("//ob:margins/ob:right", "right");
	config->margins.top = margin("//ob:margins/ob:top", "top");

	/* Theme: <theme><name>...</name></theme> (Openbox standard). load_theme
	 * falls back to the built-in default when the name is absent or not found. */
	if (auto name = parse_xpath_expr("//ob:theme/ob:name", ctxt)) {
		wb::StallScope timing("theme");
		config->theme = wb::load_theme(*name);
	} else {
		config->theme = wb::default_theme();
	}

	if (auto layout = parse_xpath_expr("//ob:theme/ob:titleLayout", ctxt)) {
		if (!layout->empty())  /* empty: the default, not "no buttons" */
			config->title_layout = *layout;
	}

	if (auto icons = parse_xpath_expr("//ob:theme/ob:icons", ctxt)) {
		/* A theme is a folder's name: no path in it. */
		if (wb::contains(*icons, '/') || *icons == "." || *icons == "..")
			wlr_log(WLR_ERROR, "Ignoring the icon theme \"%s\"", icons->c_str());
		else
			config->icon_theme = *icons;
	}

	/* Per-place fonts: <theme><font place="...">. Applied onto the loaded
	 * theme so they override its defaults. */
	parse_fonts(config.get(), ctxt);

	/* Menu behaviour: waybox extension block <waybox><menu .../></waybox>, which
	 * Openbox ignores. Attributes: submenuOpen="hover|click", hoverDelay="ms",
	 * wrap="yes|no". */
	parse_menu_behavior(config.get(), ctxt);
	parse_switcher_behavior(config.get(), ctxt);
	parse_virtual_input(config.get(), ctxt);
	parse_xwayland(config.get(), ctxt);
	parse_edge_tiling(config.get(), ctxt);
	parse_session_restore(config.get(), ctxt);
	parse_hdr(config.get(), ctxt);
	parse_outputs(config.get(), ctxt);
	parse_titlebar(config.get(), ctxt);
	parse_startup(config.get(), ctxt);
	parse_idle(config.get(), ctxt);
	parse_tearing(config.get(), ctxt);
	parse_shortcuts_inhibit(config.get(), ctxt);
	parse_bell(config.get(), ctxt);
	parse_osd(config.get(), ctxt);
	parse_cursor(config.get(), ctxt);
	parse_scripts(config.get(), ctxt);
	parse_ipc(config.get(), ctxt);
	parse_activation(config.get(), ctxt);
	parse_input_method(config.get(), ctxt);

	xmlCleanupParser();

	return config.release();  /* (the caller frees it: deinit_config) */
}

/* Say that rc.xml (or menu.xml: `title`) couldn't be read, and what Waybox does instead: in the
 * log, and as a desktop notification when notify-send is installed (after
 * a moment at startup, so the notification daemon is up). */
static void report_config_problem(const char *title, const std::string &problem, const char *instead,
		bool startup) {
	wlr_log(WLR_ERROR, "%s %s. %s", _("Configuration error:"), problem.c_str(), instead);
	auto quote = [](const std::string &text) {
		std::string q = "'";
		for (char c : text) {
			if (c == '\'')
				q += "'\\''";
			else
				q += c;
		}
		return q + "'";
	};
	std::string cmd = std::string("command -v notify-send >/dev/null && { ") +
			(startup ? "sleep 5; " : "") + "notify-send -a Waybox -u critical " +
			quote(title) + " " +
			quote(problem + "\n" + instead) + "; }";
	wb_spawn(cmd.c_str());
}

/* A config file that is missing or empty just means "no settings". */
static bool has_settings(const fs::path &path) {
	std::error_code ec;
	return fs::exists(path, ec) && fs::file_size(path, ec) > 0 && !ec;
}

struct wb_config *load_config(struct wb_server *server, std::string *problem) {
	fs::path rc_file = chosen_rc_file(server);
	if (rc_file.empty()) {
		if (problem != nullptr)
			*problem = _("Unable to determine the configuration file path.");
		return nullptr;
	}
	return load_config_file(rc_file, problem);
}

bool init_config(struct wb_server *server) {
	fs::path rc_file = chosen_rc_file(server);
	std::string problem;
	struct wb_config *config = nullptr;
	if (has_settings(rc_file)) {
		config = load_config_file(rc_file, &problem);
	} else {
		/* Missing or empty: the defaults, as a Reconfigure makes them (no
		 * config at all left the scripting socket off until one). */
		static const std::string kNoSettings =
				"<openbox_config xmlns=\"http://openbox.org/3.4/rc\"/>";
		wlr_log(WLR_INFO, "%s %s", _("No settings in"), rc_file.c_str());
		config = load_config_file(rc_file, &problem, &kNoSettings);
	}
#ifdef WB_SYSCONFDIR
	/* A broken user rc.xml: start with the system's instead, rather than
	 * half of the user's. */
	fs::path system_rc = fs::path(WB_SYSCONFDIR) / "xdg" / "waybox" / "rc.xml";
	if (config == nullptr && !problem.empty() && rc_file != system_rc &&
			has_settings(system_rc)) {
		std::string ignored;
		config = load_config_file(system_rc, &ignored);
	}
#endif
	if (!problem.empty())
		report_config_problem(_("Waybox: rc.xml has an error"), problem, config != nullptr
				? _("Using the default configuration until it is fixed.")
				: _("Using built-in defaults until it is fixed."), true);
	if (config != nullptr) {
		std::string menu_problem;
		config->menu = load_menu_file(&menu_problem, true);
		if (!menu_problem.empty())
			report_config_problem(_("Waybox: menu.xml has an error"), menu_problem,
					_("Using the default menu until it is fixed."), true);
	}
	server->config = config;
	wb::set_icon_theme(config != nullptr ? config->icon_theme : std::string());
	return config != nullptr;
}

/* Reconfigure: read rc.xml and menu.xml again. A broken file, either one,
 * leaves the current configuration in place. Returns the new config, or
 * nullptr. */
struct wb_config *reload_config(struct wb_server *server, std::string *problem_out) {
	std::string problem;
	const char *title = _("Waybox: rc.xml has an error");
	struct wb_config *config = nullptr;
	fs::path rc_file = chosen_rc_file(server);
	if (!rc_file.empty() && !has_settings(rc_file)) {
		/* Missing or empty: no settings, the defaults (as at startup). */
		static const std::string kNoSettings =
				"<openbox_config xmlns=\"http://openbox.org/3.4/rc\"/>";
		wlr_log(WLR_INFO, "%s %s", _("No settings in"), rc_file.c_str());
		config = load_config_file(rc_file, &problem, &kNoSettings);
	} else {
		config = load_config(server, &problem);
	}
	if (config != nullptr) {
		config->menu = load_menu_file(&problem, false);
		if (!problem.empty()) {
			title = _("Waybox: menu.xml has an error");
			deinit_config(config);
			config = nullptr;
		}
	}
	if (config == nullptr) {
		report_config_problem(title, problem, _("Keeping the current settings."), false);
		if (problem_out != nullptr)
			*problem_out = problem;
	}
	return config;
}

std::string agent_rc_file(struct wb_server *server, std::string *why) {
	std::vector<fs::path> candidates = rc_file_candidates();
	if (candidates.empty() || candidates.front().empty()) {
		*why = "there's no home folder to keep the user's rc.xml in";
		return {};
	}
	const fs::path &user = candidates.front();
	fs::path chosen = chosen_rc_file(server);
	std::error_code ec;
	if (chosen.lexically_normal() == user.lexically_normal() || fs::equivalent(chosen, user, ec))
		return user.string();
	if (server->config_file != nullptr) {
		*why = "Waybox was started with --config-file " + chosen.string() +
				": that file is the user's choice, not the rc.xml an assistant replaces";
		return {};
	}
	if (fs::exists(user, ec) || fs::is_symlink(user, ec)) {
		*why = "Waybox reads " + chosen.string() + " ($WB_RC_XML), not the user's " + user.string();
		return {};
	}
	return user.string();  /* (none yet: written, it's the one read) */
}

bool check_config_text(const std::string &text, std::string *problem) {
	struct wb_config *config = load_config_file("rc.xml (proposed)", problem, &text);
	if (config == nullptr)
		return false;
	deinit_config(config);
	return true;
}

void deinit_config(struct wb_config *config) {
	delete config;  /* (every member frees itself) */
}
