/* Other programs' providers: their manifests found, and the user's
 * answers pinned to each manifest's digest (agent/provider_store.hpp). */
#include "wb_test.hpp"
#include "../agent/provider_store.hpp"

#include <stdlib.h>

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
	WB_CHECK(registration_identity("/usr/bin/waybar", "/usr/bin/waybar", false) == RegisterAs::ByExecutable);
	/* Another program, or none named: refused without the token. */
	WB_CHECK(registration_identity("/usr/bin/waybar", "/usr/bin/evil", false) == RegisterAs::Refused);
	WB_CHECK(registration_identity("", "/usr/bin/waybar", false) == RegisterAs::Refused);
	/* An interpreter matches any script: never an identity. */
	WB_CHECK(registration_identity("/usr/bin/python3.14", "/usr/bin/python3.14", false) == RegisterAs::Refused);
	WB_CHECK(registration_identity("/bin/sh", "/bin/sh", false) == RegisterAs::Refused);
	/* The token, whatever the program. */
	WB_CHECK(registration_identity("/usr/bin/python3", "/usr/bin/python3", true) == RegisterAs::ByToken);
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
