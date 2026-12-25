#ifndef WB_AGENT_SETTINGS_FILES_HPP
#define WB_AGENT_SETTINGS_FILES_HPP

/*
 * The agent tools' settings files (doc/agent-tools.md, "Where the settings
 * live"): agents/tools/settings.ini in each system config folder, and in
 * the user's, unless the system's say UserSettings=ignore. Everything that
 * reads or writes one asks here which ones count.
 */
#include <string>
#include <vector>

namespace wb {

struct AgentSettingsFiles {
	/* The system's, the most preferred first (missing ones too). */
	std::vector<std::string> system;
	/* The user's; "" when it doesn't count: not read, not written. */
	std::string user;
	/* Why it doesn't, for people: a sentence with no period. */
	std::string ignored;
	/* A UserSettings= that isn't understood (the user's file counts). */
	std::string note;

	/* Those to read, the first that sets a key deciding it: the user's,
	 * then the system's. */
	std::vector<std::string> by_preference() const;
};

/* UserSettings= is decided by the first system file that sets it. One that
 * is there but can't be read, before any that does, may say "ignore": the
 * user's file doesn't count then either. */
AgentSettingsFiles agent_settings_files(const std::vector<std::string> &system_dirs,
		const std::string &user_dir);

/* This session's (the XDG config folders). */
AgentSettingsFiles agent_settings_files();

}  // namespace wb

#endif /* WB_AGENT_SETTINGS_FILES_HPP */
