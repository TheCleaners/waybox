#ifndef WB_AGENT_PORTAL_BACKEND_HPP
#define WB_AGENT_PORTAL_BACKEND_HPP

/*
 * Which backend xdg-desktop-portal uses for an interface, as portals.conf(5)
 * has it: the hub tells the compositor the file chooser's process before
 * it opens (Agent UI never takes focus), so it has to know which process
 * that will be.
 *
 * The configuration: the first folder (in precedence order) holding
 * xdg-desktop-portal/DESKTOP-portals.conf for one of XDG_CURRENT_DESKTOP's
 * desktops (in order), else xdg-desktop-portal/portals.conf. Its
 * [preferred] key for the interface, else default=, lists backends (";"):
 * the first whose NAME.portal implements the interface; "*" any (by name),
 * "none" none. Without a configuration, or none listed implementing it:
 * the first whose UseIn= names one of the desktops.
 */
#include <string>
#include <vector>

namespace wb::agent {

struct PortalSearch {
	std::vector<std::string> config_dirs;  /* in precedence order (each holding xdg-desktop-portal/) */
	std::vector<std::string> portal_dirs;  /* where NAME.portal files are, first wins */
	std::vector<std::string> desktops;     /* XDG_CURRENT_DESKTOP's, lower case */
};

/* As xdg-desktop-portal searches, from the environment. */
PortalSearch portal_search_from_env();

/* The D-Bus name of the backend for `iface` ("" when none). */
std::string portal_backend(const PortalSearch &search, const std::string &iface);

}  // namespace wb::agent

#endif /* WB_AGENT_PORTAL_BACKEND_HPP */
