/*
 * Private windows (private_windows.hpp).
 */
#include "waybox/private_windows.hpp"

#include <glib.h>

#include <algorithm>
#include <string>
#include <unordered_map>

#include "waybox/icon_loader.hpp"
#include "config.h"
#include "waybox/server.h"
#include "waybox/xdg_shell.h"

namespace wb {

namespace {

/* The apps' own wishes, by app id: read once each. */
std::unordered_map<std::string, bool> &wishes() {
	static std::unordered_map<std::string, bool> by_app;
	return by_app;
}

/* The app's desktop file: its app id as the desktop file's ID, then
 * StartupWMClass (each also case aside). Not a file named as part of the
 * id: that isn't the app's. */
bool app_says_private(const std::string &app_id) {
	if (app_id.empty())
		return false;
	auto [it, fresh] = wishes().try_emplace(app_id, false);
	if (!fresh)
		return it->second;
	auto text = desktop_file_text(app_id);
	if (!text)
		text = desktop_file_by_wm_class(app_id);
	it->second = text && desktop_file_says_private(*text);
	return it->second;
}

}  // namespace

PrivateBy window_private_by(struct wb_server *server, struct wb_toplevel *t) {
	if (t == nullptr)
		return PrivateBy::None;
	const char *app_id = view_app_id(t), *title = view_title(t);
	if (server->config != nullptr)
		if (auto said = rules_say_private(server->config->app_rules, app_id ? app_id : "",
				title ? title : "", t->tag))
			return *said ? PrivateBy::Rule : PrivateBy::None;
	return app_says_private(app_id ? app_id : "") ? PrivateBy::App : PrivateBy::None;
}

void private_windows_forget() {
	wishes().clear();
	desktop_files_forget();
}

}  // namespace wb
