#ifndef WB_PRIVATE_WINDOWS_HPP
#define WB_PRIVATE_WINDOWS_HPP

/*
 * Private windows (doc/agent-tools.md, "Private windows"): kept from
 * assistants' captures, their titles withheld from window_titles. Who
 * decides, first first:
 * 1. the user's rules: the first rule that matches the window and says
 *    <private> (yes or no) decides, over everything below;
 * 2. the app's own hint: X-AgentTools-Sensitive=true in the [Desktop Entry]
 *    of its desktop file (<app id>.desktop in the XDG data folders, as
 *    Flatpak exports it): its content is sensitive, so kept from
 *    assistants. Only ever about itself, so honored from anyone;
 * 3. otherwise not private.
 * (A surface's own sensitive hint at run time, wayland-protocols #95,
 * comes when that protocol is agreed.)
 */
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "waybox/applications.hpp"

struct wb_server;
struct wb_toplevel;

namespace wb {

/* What the rules say about a window: nothing if no matching rule says. */
std::optional<bool> rules_say_private(const std::vector<AppRule> &rules, std::string_view app_id,
		std::string_view title, std::string_view tag = {});

/* What a desktop file's text says of its app (X-AgentTools-Sensitive). */
bool desktop_file_says_private(std::string_view text);

/* Who made a window private, now (its current app id and title). */
enum class PrivateBy { None, Rule, App };
PrivateBy window_private_by(struct wb_server *server, struct wb_toplevel *toplevel);
/* The decision. */
inline bool window_is_private(struct wb_server *server, struct wb_toplevel *toplevel) {
	return window_private_by(server, toplevel) != PrivateBy::None;
}

/* The apps' own wishes are read once each; dropped on reconfigure (a new
 * install, a changed desktop file). */
void private_windows_forget();

}  // namespace wb

#endif /* WB_PRIVATE_WINDOWS_HPP */
