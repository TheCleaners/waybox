#ifndef WB_THEME_HPP
#define WB_THEME_HPP

#include "waybox/enum_names.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb {

/*
 * Theme model for compositor-drawn UI (menus, titlebars, OSD, SSD).
 *
 * The shape mirrors Openbox's themerc so existing Openbox themes can be parsed
 * verbatim, while still serving richer original themes. This header is the pure
 * data model + parser (no rendering, no wlroots); the scene/Cairo renderer
 * consumes a Theme. Parsing and colour handling are unit-tested.
 */

struct Color {
	uint8_t r = 0;
	uint8_t g = 0;
	uint8_t b = 0;
	uint8_t a = 255;
	bool operator==(const Color &) const = default;  /* (and !=) */
};


/* A themerc "texture" — a fill for a region. Only the colour(s) and a coarse
 * type are modelled for now; the renderer can start with a solid fill and grow
 * gradient/image support later. */
enum class TextureType {
	Solid,
	Gradient,
};

struct Texture {
	TextureType type = TextureType::Solid;
	Color color;     /* themerc <prefix>.bg.color */
	Color color_to;  /* themerc <prefix>.bg.colorTo (gradient end) */
};

/* A font, by Pango family/size. Lives here (not render.hpp) so the pure theme
 * and style layers can reference it without pulling in Cairo. */
struct FontSpec {
	std::string family = "sans";
	int size_pt = 10;
	int weight = 400;     /* 100..1000: 400 normal, 700 bold */
	bool italic = false;  /* <slant>italic</slant> (or oblique) */
	int width = 100;      /* percent: 75 condensed, 125 expanded */
	bool bold() const { return weight >= 600; }
};

/* Text alignment for labels (themerc *.text.justify). */
enum class Justify {
	Left,
	Center,
	Right,
};

/*
 * Raw themerc sections. These mirror the file's key namespaces 1:1 (colours and
 * textures as written); the resolved, render-ready presentation structs live in
 * style.hpp and are derived from these. Keeping the file model separate from the
 * render model lets richer themes/settings compose presentation from more than
 * just themerc later.
 */

/* themerc window.{active,inactive}.* — one full per-state decoration section. */
struct WindowColors {
	Texture title_bg;          /* window.*.title.bg */
	Texture label_bg;          /* window.*.label.bg */
	Color label_text;          /* window.*.label.text.color */
	Color border_color{0, 0, 0, 255};  /* window.*.border.color */
	Color client_color{0, 0, 0, 255};  /* window.*.client.color (frame/client line) */
	Texture handle_bg;         /* window.*.handle.bg */
	Texture grip_bg;           /* window.*.grip.bg */
	Texture button_bg;         /* window.*.button.unpressed.bg */
	Texture button_hover_bg;   /* window.*.button.*.hover.bg (accent on hover) */
	Texture button_pressed_bg; /* window.*.button.*.pressed.bg (held-down) */
	bool button_bg_parentrelative = false;  /* normal button bg = titlebar bg */
	Color button_icon{0, 0, 0, 255};          /* button.unpressed.image.color */
	Color button_icon_hover{0, 0, 0, 255};    /* button.hover.image.color */
	Color button_icon_pressed{0, 0, 0, 255};  /* button.pressed.image.color */
	Color button_icon_disabled{0x80, 0x80, 0x80, 255};  /* button.disabled.image.color */
};

/* themerc menu.* */
struct MenuColors {
	Texture title_bg;
	Color title_text;
	Texture items_bg;
	Color items_text;
	Texture items_active_bg;
	Color items_active_text;
	Color separator;
};

/* themerc osd.* (Openbox's on-screen display keys): each only where the
 * theme sets it; otherwise the displays keep the menu's look. */
struct OsdColors {
	Texture bg;              /* osd.bg */
	bool bg_set = false;
	Texture hilight_bg;      /* osd.hilight.bg: the switcher's selected row */
	bool hilight_set = false;
	Texture unhilight_bg;    /* osd.unhilight.bg: the desktop popup's other desktops */
	bool unhilight_set = false;
	Color text;              /* osd.label.text.color, osd.inactive.label.text.color */
	bool text_set = false;
	Color active_text;       /* osd.active.label.text.color: the selected row's */
	bool active_text_set = false;
	int border_width = -1;   /* osd.border.width; -1: not set */
	Color border_color;      /* osd.border.color */
	bool border_color_set = false;
};

struct Theme {
	int border_width = 1;
	Color border_color{0, 0, 0, 255};  /* global fallback border colour */
	int padding_x = 4;
	int padding_y = 3;
	int handle_width = 0;              /* window.handle.width */
	Justify label_justify = Justify::Left;  /* window.label.text.justify */
	int menu_overlap_x = 0;
	int menu_overlap_y = 0;

	/* waybox extensions (Openbox ignores these themerc keys). */
	int menu_corner_radius = 0;        /* waybox.menu.corner.radius */
	int menu_item_spacing = 0;         /* waybox.menu.item.spacing */
	double menu_opacity = 1.0;         /* waybox.menu.opacity (0..1) */
	int window_corner_radius = 0;      /* waybox.window.corner.radius */

	WindowColors window_active;
	WindowColors window_inactive;
	MenuColors menu;
	OsdColors osd;

	/* Per-place fonts (rc.xml <theme><font place="...">). Openbox keeps fonts
	 * in rc.xml rather than themerc; config.cpp fills these in. All default to
	 * the FontSpec default (sans 10pt). */
	FontSpec font_active_title;     /* place="ActiveWindow" */
	FontSpec font_inactive_title;   /* place="InactiveWindow" */
	FontSpec font_menu_header;      /* place="MenuHeader" */
	FontSpec font_menu_item;        /* place="MenuItem" */
	FontSpec font_osd;              /* place="ActiveOnScreenDisplay" */
};

/*
 * Parse a colour as written in themerc: "#rgb", "#rrggbb", "#rrggbbaa",
 * X11 "rgb:rr/gg/bb", or a small set of named colours (case-insensitive).
 * Returns std::nullopt if it cannot be parsed.
 */
std::optional<Color> parse_color(std::string_view spec);

/* Parse a themerc justify value ("left"/"center"/"centre"/"right"). */
template <>
struct EnumNames<Justify> {
	static constexpr std::pair<Justify, std::string_view> table[] = {
		{Justify::Left, "left"},
		{Justify::Center, "center"},
		{Justify::Center, "centre"},
		{Justify::Right, "right"},
	};
};
inline std::optional<Justify> justify_from_name(std::string_view name) { return enum_from_name<Justify>(name); }

/* The configurable text "places" for fonts (rc.xml <theme><font place="...">),
 * mapping Openbox's place names to the Theme's font fields. */
enum class FontPlace {
	ActiveWindow,
	InactiveWindow,
	MenuHeader,
	MenuItem,
	OnScreenDisplay,
};

/* Map an Openbox font place name to a FontPlace (case-insensitive). Recognises
 * the Openbox names plus the OSD aliases; returns nullopt if unknown. */
template <>
struct EnumNames<FontPlace> {
	static constexpr std::pair<FontPlace, std::string_view> table[] = {
		{FontPlace::ActiveWindow, "ActiveWindow"},
		{FontPlace::InactiveWindow, "InactiveWindow"},
		{FontPlace::MenuHeader, "MenuHeader"},
		{FontPlace::MenuItem, "MenuItem"},
		{FontPlace::OnScreenDisplay, "OnScreenDisplay"},
		{FontPlace::OnScreenDisplay, "ActiveOnScreenDisplay"},
		{FontPlace::OnScreenDisplay, "InactiveOnScreenDisplay"},
	};
	static constexpr bool ignore_case = true;
};
inline std::optional<FontPlace> font_place_from_name(std::string_view name) { return enum_from_name<FontPlace>(name); }

/* A Theme with the built-in defaults (a neutral fallback). */
Theme default_theme();

/*
 * Parse themerc file contents into a Theme, starting from default_theme().
 * Unknown keys and malformed lines are ignored; "!" begins a comment.
 */
Theme parse_themerc(std::string_view contents);

/*
 * Ordered candidate themerc paths for a theme named `name`, following the
 * Openbox/XDG convention <themedir>/<name>/openbox-3/themerc across the theme
 * directories: $XDG_DATA_HOME/themes (or ~/.local/share/themes), ~/.themes,
 * and each $XDG_DATA_DIRS/themes (default /usr/local/share, /usr/share). Pure
 * (env passed in, no filesystem access) so it can be unit-tested; empty env
 * strings fall back to defaults.
 */
std::vector<std::string> themerc_search_paths(std::string_view name,
		std::string_view home, std::string_view xdg_data_home,
		std::string_view xdg_data_dirs);

/*
 * Load the theme named `name`: resolve it via themerc_search_paths() against
 * the real environment, parse the first themerc that exists, or return
 * default_theme() if none is found.
 */
Theme load_theme(std::string_view name);

}  // namespace wb

#endif /* WB_THEME_HPP */
