/*
 * Private windows, the parts without the compositor (private_windows.hpp):
 * what the rules say, what a desktop file says. Unit-tested.
 */
#include "waybox/private_windows.hpp"

#include <glib.h>

#include <algorithm>

namespace wb {

std::optional<bool> rules_say_private(const std::vector<AppRule> &rules, std::string_view app_id,
		std::string_view title, std::string_view tag) {
	/* The first matching rule that says it: a broad rule before it (one
	 * maximizing everything) doesn't swallow it. */
	auto it = std::ranges::find_if(rules, [&](const AppRule &r) {
		return r.keep_private && app_rule_matches(r, app_id, title, tag);
	});
	return it != rules.end() ? it->keep_private : std::nullopt;
}

bool desktop_file_says_private(std::string_view text) {
	/* (desktop files as GLib reads them: a malformed one says nothing) */
	GKeyFile *kf = g_key_file_new();
	gboolean yes = FALSE;
	if (g_key_file_load_from_data(kf, text.data(), text.size(), G_KEY_FILE_NONE, nullptr))
		yes = g_key_file_get_boolean(kf, G_KEY_FILE_DESKTOP_GROUP, "X-AgentTools-Sensitive", nullptr);
	g_key_file_free(kf);
	return yes;
}

}  // namespace wb
