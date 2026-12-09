#ifndef WB_CLIENT_MENU_HPP
#define WB_CLIENT_MENU_HPP

#include <string>
#include <string_view>
#include <vector>

#include "waybox/menu.hpp"
#include "waybox/desktops.hpp"

namespace wb {

/*
 * The window menu (Openbox's built-in "client-menu"), opened with
 * ShowMenu client-menu: from the titlebar's right button or Alt+Space by
 * default. Its entries depend on the window, so it is built each time it
 * opens. Pure; the live part is in seat.cpp.
 */

constexpr std::string_view kClientMenuId = "client-menu";
constexpr std::string_view kClientMenuDesktopsId = "client-menu-desktops";
constexpr std::string_view kClientMenuLayerId = "client-menu-layer";

struct ClientMenuState {
	std::vector<std::string> desktop_names;  /* one per desktop */
	DesktopIndex desktop;     /* the window's desktop */
	bool omnipresent = false;
	int layer = 0;            /* -1 always below, 0 normal, 1 always on top */
	bool maximized = false;
	bool shaded = false;
	bool decorated = false;
	bool can_decorate = true;  /* false for a client that draws its own */
	/* "Ask AI about this window": the asks offered (id, label), in order;
	 * none: no entry, one: the entry, several: a submenu of their labels. */
	std::vector<std::pair<std::string, std::string>> asks;
};

constexpr std::string_view kClientMenuAskId = "client-menu-ask";

MenuFile build_client_menu(const ClientMenuState &state);

/* The About card's lines: what's running. */
struct AboutInfo {
	std::string version;     /* git describe, or the release */
	std::string wlroots;     /* the wlroots it was built with */
	std::string renderer;    /* "GPU (Vulkan)", "GPU (OpenGL ES)", "software" */
	bool xwayland = false;
	int monitors = 0;
};
constexpr std::string_view kProjectUrl = "https://github.com/TheCleaners/waybox";

}  // namespace wb

#endif /* WB_CLIENT_MENU_HPP */
