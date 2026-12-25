/* Which agent settings files count: UserSettings= in the system's
 * (include/waybox/agent_settings_files.hpp). */
#include "wb_test.hpp"
#include "waybox/agent_settings_files.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

/* Two system folders and the user's, removed at the end. */
struct Folders {
	fs::path top;
	Folders() {
		std::string name = (fs::temp_directory_path() / "waybox-settings-files-XXXXXX").string();
		if (mkdtemp(name.data()) == nullptr)
			throw std::runtime_error("no temporary folder");
		top = name;
	}
	~Folders() {
		std::error_code ec;
		fs::remove_all(top, ec);
	}
	fs::path file(const char *dir) const { return top / dir / "agents/tools/settings.ini"; }
	void write(const char *dir, const std::string &text) const {
		fs::create_directories(file(dir).parent_path());
		std::ofstream(file(dir)) << text;
	}
	void remove(const char *dir) const { fs::remove_all(top / dir); }
	wb::AgentSettingsFiles files() const {
		return wb::agent_settings_files({(top / "first").string(), (top / "second").string()},
				(top / "user").string());
	}
};

const std::string kIgnore = "[Agent Tools]\nUserSettings=ignore\n";

}  // namespace

WB_TEST(agent_settings_files_as_usual) {
	Folders f;
	std::vector<std::string> all{f.file("user").string(), f.file("first").string(), f.file("second").string()};
	/* None there; then the system's, silent on it. */
	WB_CHECK(f.files().by_preference() == all);
	WB_CHECK(f.files().ignored.empty());
	f.write("first", "[Agent Tools]\nEnabled=true\n");
	f.write("second", "[Levels]\nUserSettings=ignore\n");  /* (another section's) */
	WB_CHECK(f.files().by_preference() == all);
	/* The user's file can't set it. */
	f.write("user", kIgnore);
	WB_CHECK(f.files().user == f.file("user").string());
	WB_CHECK(f.files().ignored.empty());
}

WB_TEST(agent_settings_files_ignored) {
	Folders f;
	std::vector<std::string> system{f.file("first").string(), f.file("second").string()};
	f.write("user", "[Agent Tools]\nUserSettings=read\n");
	f.write("second", kIgnore);
	WB_CHECK(f.files().by_preference() == system);
	WB_CHECK(f.files().user.empty());
	WB_CHECK(f.files().ignored == f.file("second").string() + " says UserSettings=ignore");
	/* A line that is no key doesn't hide it, nor does its case. */
	f.write("second", "[Agent Tools]\nnot a key\nUserSettings = Ignore\n");
	WB_CHECK(f.files().user.empty());
}

WB_TEST(agent_settings_files_first_decides) {
	Folders f;
	f.write("second", kIgnore);
	f.write("first", "[Agent Tools]\nEnabled=true\n");  /* (doesn't set it) */
	WB_CHECK(f.files().user.empty());
	f.write("first", "[Agent Tools]\nUserSettings=\n");
	WB_CHECK(!f.files().user.empty());
	WB_CHECK(f.files().note.empty());
	f.write("first", "[Agent Tools]\nUserSettings=ignroe\n");
	WB_CHECK(!f.files().user.empty());
	WB_CHECK(f.files().note.find("UserSettings=ignroe") != std::string::npos);
	f.write("first", kIgnore);
	f.write("second", "[Agent Tools]\nUserSettings=\n");
	WB_CHECK(f.files().user.empty());
}

WB_TEST(agent_settings_files_unreadable) {
	Folders f;
	/* There, but no file to read: it may say so. */
	fs::create_directories(f.file("second"));
	WB_CHECK(f.files().user.empty());
	WB_CHECK(f.files().ignored.find("can't be read") != std::string::npos);
	/* One before it that decides: nothing left open. */
	f.write("first", "[Agent Tools]\nUserSettings=\n");
	WB_CHECK(!f.files().user.empty());
	/* A link to nothing, before one that says otherwise. */
	f.remove("first");
	f.remove("second");
	fs::create_directories(f.file("first").parent_path());
	fs::create_symlink("gone.ini", f.file("first"));
	f.write("second", "[Agent Tools]\nUserSettings=\n");
	WB_CHECK(f.files().user.empty());
	/* The user's own being unreadable is no matter of this. */
	f.remove("first");
	fs::create_directories(f.file("user"));
	WB_CHECK(!f.files().user.empty());
}
