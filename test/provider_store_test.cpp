/* Other programs' providers: their manifests found, and the user's
 * answers pinned to each manifest's digest (agent/provider_store.hpp). */
#include "wb_test.hpp"
#include "../agent/provider_store.hpp"

#include <stdlib.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>

using wb::agent::Approvals;
using wb::agent::discover_manifests;
namespace fs = std::filesystem;

namespace {

struct Tree {
	fs::path root;
	Tree() {
		char tmpl[] = "/tmp/wb-providerstore-XXXXXX";
		root = mkdtemp(tmpl);
	}
	~Tree() { fs::remove_all(root); }
	void write(const fs::path &rel, const std::string &text) const {
		fs::create_directories((root / rel).parent_path());
		std::ofstream(root / rel) << text;
	}
	std::string dir(const char *rel) const { return (root / rel).string(); }
};

std::string manifest(const std::string &id, const std::string &extra = {}) {
	return "[Provider]\nId=" + id + "\nName=" + id + "\nExec=/usr/bin/" + id + "\n" + extra +
			"\n[Tool get]\nSensitivity=read\nDescription=Gets it\n";
}

}  // namespace

WB_TEST(provider_manifests_found_the_users_first) {
	Tree t;
	t.write("home/agents/tools/a.ini", manifest("org.example.A", "Description=mine\n"));
	t.write("sys/agents/tools/a.ini", manifest("org.example.A", "Description=the package's\n"));
	t.write("sys/agents/tools/b.ini", manifest("org.example.B"));
	t.write("sys/agents/tools/settings.ini", "[Agent Tools]\nEnabled=true\n");
	t.write("sys/agents/tools/broken.ini", "[Provider]\nName=no id\n");
	t.write("sys/agents/tools/odd.ini", "[Provider]\nId=org.example.Odd\nMode=telepathy\n");
	auto all = discover_manifests(t.dir("home"), {t.dir("sys")});
	WB_CHECK(all.size() == 4);  /* (a, b, broken, odd: not settings.ini) */
	auto find = [&](const std::string &name) -> const wb::agent::ManifestFile * {
		for (const auto &m : all)
			if (fs::path(m.path).filename() == name)
				return &m;
		return nullptr;
	};
	WB_CHECK(find("a.ini") && find("a.ini")->manifest.description == "mine");
	WB_CHECK(find("b.ini") && find("b.ini")->manifest.mode == "activated" &&
			find("b.ini")->manifest.exec == "/usr/bin/org.example.B" && find("b.ini")->digest.starts_with("sha256:"));
	WB_CHECK(find("broken.ini") && !find("broken.ini")->manifest.error.empty());
	WB_CHECK(find("odd.ini") && find("odd.ini")->manifest.error.find("Mode=") != std::string::npos);
}

WB_TEST(provider_approvals_pinned_to_the_manifest) {
	Tree t;
	std::string path = t.dir("state") + "/providers.ini";
	Approvals a;
	a.load(path);
	using S = Approvals::State;
	WB_CHECK(a.state("org.example.A", "sha256:1") == S::Pending);
	a.approve("org.example.A", "sha256:1");
	a.refuse("org.example.B", "sha256:2");
	WB_CHECK(a.save());
	Approvals b;
	b.load(path);
	WB_CHECK(b.state("org.example.A", "sha256:1") == S::Approved);
	WB_CHECK(b.state("org.example.B", "sha256:2") == S::Refused);
	/* A changed manifest: pending again, whatever was said of the old one. */
	WB_CHECK(b.state("org.example.A", "sha256:changed") == S::Pending);
	WB_CHECK(b.state("org.example.B", "sha256:changed") == S::Pending);
	WB_CHECK((fs::status(path).permissions() & fs::perms::others_read) == fs::perms::none);
	/* The tools' definitions pinned with the approval, kept, and dropped
	 * by an approval anew or a withdrawal. */
	b.pin_definitions("org.example.A", "sha256:defs");
	b.save();
	Approvals c;
	c.load(path);
	WB_CHECK(c.definitions("org.example.A") == "sha256:defs");
	c.approve("org.example.A", "sha256:1");
	WB_CHECK(c.definitions("org.example.A").empty());
	c.forget("org.example.A");
	WB_CHECK(c.state("org.example.A", "sha256:1") == S::Pending);
}

WB_TEST(provider_registration_identity) {
	using wb::agent::RegisterAs;
	using wb::agent::registration_identity;
	/* Its own program: known by it. */
	WB_CHECK(registration_identity("/usr/bin/waybar", "/usr/bin/waybar", false, false) == RegisterAs::ByExecutable);
	/* Another program, or none named: refused without the token. */
	WB_CHECK(registration_identity("/usr/bin/waybar", "/usr/bin/evil", false, false) == RegisterAs::Refused);
	WB_CHECK(registration_identity("", "/usr/bin/waybar", false, false) == RegisterAs::Refused);
	/* An interpreter matches any script: never an identity. */
	WB_CHECK(registration_identity("/usr/bin/python3.14", "/usr/bin/python3.14", false, false) == RegisterAs::Refused);
	WB_CHECK(registration_identity("/bin/sh", "/bin/sh", false, false) == RegisterAs::Refused);
	/* The token, whatever the program. */
	WB_CHECK(registration_identity("/usr/bin/python3", "/usr/bin/python3", false, true) == RegisterAs::ByToken);
	WB_CHECK(wb::agent::interpreter_program("/usr/bin/perl5.40") && wb::agent::interpreter_program("node") &&
			!wb::agent::interpreter_program("/usr/bin/waybar") && !wb::agent::interpreter_program("/usr/bin/shiny"));
}

WB_TEST(provider_argument_lines) {
	auto schema = *wb::json::parse(R"({"type":"object","required":["text"],"properties":{
		"text":{"type":"string","description":"what to say"},
		"mode":{"enum":["loud","soft"]},
		"opts":{"type":"object","properties":{"repeat":{"type":["integer","null"]}}}}})");
	auto lines = wb::agent::argument_lines(schema);
	WB_CHECK((lines == std::vector<std::string>{
			"  mode (any) (one of: loud, soft)",
			"  opts (object)",
			"    repeat (integer or null)",
			"  text (string, required): what to say"}));
	WB_CHECK(wb::agent::argument_lines(*wb::json::parse("{}")) == std::vector<std::string>{"  (no arguments)"});
	auto few = wb::agent::argument_lines(schema, 2);
	WB_CHECK(few.size() == 3 && few.back() == "  \u2026 2 more");
}

WB_TEST(provider_approval_digest_translations) {
	using wb::agent::approval_digest;
	std::string base = "[Provider]\nId=org.x.Y\nName=Y\nName[de]=Ypsilon\nName[fr]=Igrec\n"
			"[Tool a]\nDescription=Does a\nDescription[de]=Macht a\n";
	std::vector<std::string> de{"de_DE.UTF-8", "de_DE", "de"};
	/* A translation in a language the user doesn't read: nothing changed. */
	std::string fr_changed = base;
	fr_changed.replace(fr_changed.find("Igrec"), 5, "Autre");
	WB_CHECK(approval_digest(base, de) == approval_digest(fr_changed, de));
	std::string fr_added = base + "Description[fr]=Fait a\n";
	WB_CHECK(approval_digest(base, de) == approval_digest(fr_added, de));
	/* One in theirs, or the untranslated text: changed. */
	std::string de_changed = base;
	de_changed.replace(de_changed.find("Macht a"), 7, "Macht b");
	WB_CHECK(approval_digest(base, de) != approval_digest(de_changed, de));
	std::string plain_changed = base;
	plain_changed.replace(plain_changed.find("Does a"), 6, "Does b");
	WB_CHECK(approval_digest(base, de) != approval_digest(plain_changed, de));
	WB_CHECK(approval_digest(base, de) != approval_digest(base, {"fr"}));
	WB_CHECK((wb::agent::translated_languages(base) == std::vector<std::string>{"de", "fr"}));
	WB_CHECK((wb::agent::user_languages({"de_DE.UTF-8", "de", "C", "POSIX"}) ==
			std::vector<std::string>{"de_DE.UTF-8", "de"}));
}

WB_TEST(provider_approvals_languages_kept) {
	char dir[] = "/tmp/wb-approvals-XXXXXX";
	WB_CHECK(mkdtemp(dir) != nullptr);
	std::string path = std::string(dir) + "/providers.ini";
	wb::agent::Approvals a;
	a.load(path);
	a.approve("org.x.Y", "sha256:1");
	a.pin_definitions("org.x.Y", "sha256:d");
	a.set_languages("org.x.Y", {"de_DE", "de"});
	a.reapprove("org.x.Y", "sha256:2");  /* (another language reviewed) */
	WB_CHECK(a.save());
	wb::agent::Approvals b;
	b.load(path);
	WB_CHECK(b.state("org.x.Y", "sha256:2") == wb::agent::Approvals::State::Approved);
	WB_CHECK(b.definitions("org.x.Y") == "sha256:d");
	WB_CHECK((b.languages("org.x.Y") == std::vector<std::string>{"de_DE", "de"}));
	WB_CHECK(!b.languages("org.x.Z"));  /* (nothing said of it) */
	std::remove(path.c_str());
	rmdir(dir);
}

WB_TEST(mute_identity_names_the_script) {
	using wb::agent::mute_identity;
	auto none = [](const std::string &) { return false; };
	/* A program of its own: itself. */
	WB_CHECK(mute_identity("/usr/bin/pushy", {"pushy", "--loud"}, none) == "/usr/bin/pushy");
	/* An interpreter: its script, or its module; never the interpreter alone. */
	WB_CHECK(mute_identity("/usr/bin/python3.14", {"python3", "-u", "/home/u/pushy.py", "x"}, none) ==
			"/usr/bin/python3.14 /home/u/pushy.py");
	WB_CHECK(mute_identity("/usr/bin/python3", {"python3", "-m", "pushy.main"}, none) == "/usr/bin/python3 -m pushy.main");
	WB_CHECK(mute_identity("/usr/bin/node", {"node", "server.js"}, none) == "/usr/bin/node server.js");
	/* Through env: the interpreter env runs, then its script. */
	WB_CHECK(mute_identity("/usr/bin/env", {"env", "LANG=C", "python3", "/opt/a.py"}, none) ==
			"/usr/bin/env python3 /opt/a.py");
	WB_CHECK(mute_identity("/usr/bin/env", {"env", "pushy"}, none) == "/usr/bin/env pushy");
	/* No script to name: not muted at all. */
	WB_CHECK(mute_identity("/usr/bin/python3", {"python3", "-c", "print(1)"}, none).empty());
	WB_CHECK(mute_identity("/usr/bin/node", {"node", "-e", "x"}, none).empty());
	WB_CHECK(mute_identity("/usr/bin/python3", {"python3"}, none).empty());
	WB_CHECK(mute_identity("", {}, none).empty());
}

WB_TEST(scripts_by_their_own_say) {
	using wb::agent::mute_identity;
	using wb::agent::registration_identity;
	using wb::agent::RegisterAs;
	/* A runtime no list knows: its script says what it is (#!). */
	auto script = [](const std::string &a) { return a == "/home/u/bot.zr"; };
	WB_CHECK(mute_identity("/usr/bin/zigrun", {"zigrun", "--fast", "/home/u/bot.zr"}, script) ==
			"/usr/bin/zigrun /home/u/bot.zr");
	/* A program of its own given a file that isn't a script: itself. */
	WB_CHECK(mute_identity("/usr/bin/pushy", {"pushy", "/etc/pushy.conf"}, script) == "/usr/bin/pushy");
	/* An executable running a script is no identity, guessed or not. */
	WB_CHECK(registration_identity("/usr/bin/zigrun", "/usr/bin/zigrun", true, false) == RegisterAs::Refused);
	/* declares_script reads the file's first two bytes. */
	char dir[] = "/tmp/wb-script-XXXXXX";
	WB_CHECK(mkdtemp(dir) != nullptr);
	std::string yes = std::string(dir) + "/a", no = std::string(dir) + "/b";
	std::ofstream(yes) << "#!/usr/bin/zigrun\nprint 1\n";
	std::ofstream(no) << "[Section]\n";
	std::string comment = std::string(dir) + "/c";
	std::ofstream(comment) << "# a comment, not a script\n";
	WB_CHECK(wb::agent::declares_script(yes) && !wb::agent::declares_script(no) &&
			!wb::agent::declares_script(comment) && !wb::agent::declares_script(std::string(dir) + "/missing"));
	std::remove(yes.c_str());
	std::remove(no.c_str());
	std::remove(comment.c_str());
	rmdir(dir);
}
