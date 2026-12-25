/*
 * Which of the agent tools' settings files count (agent_settings_files.hpp).
 */
#include "waybox/agent_settings_files.hpp"

#include <cerrno>
#include <optional>
#include <sys/stat.h>

#include <glib.h>

#include "waybox/atomic_file.hpp"
#include "waybox/ini_doc.hpp"

namespace wb {

namespace {

constexpr const char *kFile = "/agents/tools/settings.ini";
constexpr size_t kMaxSettings = 1024 * 1024;

/* Nothing by that name (a link to nothing is something: what it stands for
 * can't be read; so is a folder that can't be looked into). */
bool missing(const std::string &path) {
	struct stat st;
	return lstat(path.c_str(), &st) != 0 && (errno == ENOENT || errno == ENOTDIR);
}

}  // namespace

std::vector<std::string> AgentSettingsFiles::by_preference() const {
	std::vector<std::string> out;
	if (!user.empty())
		out.push_back(user);
	out.insert(out.end(), system.begin(), system.end());
	return out;
}

AgentSettingsFiles agent_settings_files(const std::vector<std::string> &system_dirs,
		const std::string &user_dir) {
	AgentSettingsFiles files;
	for (const std::string &dir : system_dirs)
		files.system.push_back(dir + kFile);
	files.user = user_dir + kFile;
	for (const std::string &path : files.system) {
		std::optional<std::string> text = read_regular_file(path, kMaxSettings);
		if (!text) {
			if (missing(path))
				continue;
			files.ignored = path + " can't be read, and may say UserSettings=ignore";
			files.user.clear();
			break;
		}
		std::optional<std::string> v = ini::Document::parse(*text).get("Agent Tools", "UserSettings");
		if (!v)
			continue;
		if (g_ascii_strcasecmp(v->c_str(), "ignore") == 0) {
			files.ignored = path + " says UserSettings=ignore";
			files.user.clear();
		} else if (!v->empty()) {
			files.note = path + ": UserSettings=" + *v + " isn't \"ignore\": the user's settings count";
		}
		break;
	}
	return files;
}

AgentSettingsFiles agent_settings_files() {
	std::vector<std::string> system;
	for (const char *const *d = g_get_system_config_dirs(); *d != nullptr; ++d)
		system.emplace_back(*d);
	return agent_settings_files(system, g_get_user_config_dir());
}

}  // namespace wb
