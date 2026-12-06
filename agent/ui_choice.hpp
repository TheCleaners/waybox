#ifndef WB_AGENT_UI_CHOICE_HPP
#define WB_AGENT_UI_CHOICE_HPP

/*
 * The user's choice of what shows Agent UI (doc/agent-tools.md, "UI
 * providers"): settings.ini's [Agent UI], a key per kind.
 *
 *   [Agent UI]
 *   ask=org.example.Prompter;org.waybox.AgentUI
 *   progress=off
 *
 * A list of UI provider Ids is tried first, in its order; the rest
 * follow as without a choice (installed ones in Id order, then Waybox's
 * window), so the choice never leaves a kind with nothing to show it.
 * "off" turns the kind off: its requests are refused, the agent told why.
 * notify and pick_file (never a provider's) can only be turned off.
 *
 * A distribution's file, then the user's, each key over the one before.
 * Pure; unit-tested.
 */
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace wb::agent {

struct UiChoice {
	struct Kind {
		bool off = false;
		std::vector<std::string> first;  /* provider Ids, in order */
		bool operator==(const Kind &) const = default;
	};
	std::map<std::string, Kind> kinds;

	/* One file's [Agent UI] over what's set; what's wrong goes to notes. */
	void apply(std::string_view ini_text, std::vector<std::string> &notes);
	bool off(const std::string &kind) const;
	/* `ids` (the providers that could show it, in Id order) as tried for
	 * `kind`: the chosen first, then the rest. */
	std::vector<std::string> order(const std::string &kind, const std::vector<std::string> &ids) const;
	bool operator==(const UiChoice &) const = default;
};

/* Every Agent UI kind, in the order settings show them. */
const std::vector<std::string> &ui_choice_kinds();
/* The kinds a UI provider can be chosen for (the rest only turned off). */
bool ui_choice_by_provider(const std::string &kind);

}  // namespace wb::agent

#endif /* WB_AGENT_UI_CHOICE_HPP */
