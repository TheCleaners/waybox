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

WB_TEST(provider_definition_lines_leave_nothing_out) {
	auto v = *wb::json::parse(R"({"name":"a","deep":{"list":[1,"two",{"three":"d\u202eeep\nline"}],"e":{},"f":[]},
		"long":[")" + std::string(200, 'x') + R"("]})");
	auto lines = wb::agent::json_lines(v);
	std::string all;
	for (const std::string &l : lines)
		all += l + "\n";
	auto back = wb::json::parse(all);
	WB_CHECK(back && *back == v);
	WB_CHECK(std::ranges::find(lines, "  \"name\": \"a\",") != lines.end() ||
			std::ranges::find(lines, "  \"name\": \"a\"") != lines.end());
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

namespace {

/* As Flatpak exports it (checked with 1.18.6). */
std::string exported(const std::string &flatpak, const std::string &id, const std::string &group = {}) {
	return "[Desktop Entry]\nType=Application\nName=Notes\nName[de]=Notizen\nIcon=notes\n"
			"Exec=/usr/bin/flatpak run --branch=stable --arch=x86_64 --command=x " + flatpak + "\n"
			"X-Flatpak=" + flatpak + "\nImplements=org.example.Other1;org.freedesktop.AgentProvider1;\n\n"
			"[org.freedesktop.AgentProvider1]\nVersion=1\nId=" + id + "\nMode=registers\n" + group +
			"Tool1=find_notes\nTool1-Sensitivity=read\nTool1-Description=Finds notes\n"
			"Tool1-Description[de]=Findet Notizen\n"
			"Tool12-Replaces=text ~/notes.txt\nTool12=add\nTool12-Sensitivity=act\n";
}

std::string replaced(std::string text, const std::string &from, const std::string &to) {
	size_t at = text.find(from);
	WB_CHECK(at != std::string::npos);
	return at == std::string::npos ? text : text.replace(at, from.size(), to);
}

}  // namespace

WB_TEST(sandboxed_manifest_read_from_its_desktop_file) {
	using wb::agent::sandboxed_manifest;
	const std::string id = "org.example.Notes", good = exported(id, id);
	auto m = sandboxed_manifest(id, "/x", good);
	WB_CHECK(m.has_value());
	if (!m)
		return;
	WB_CHECK(m->manifest.error.empty() && m->sandboxed() && m->app_id == id && m->manifest.id == id);
	WB_CHECK(m->manifest.name == "Notes" && m->manifest.icon == "notes" && m->manifest.tools.size() == 2);
	const auto &find = m->manifest.tools["find_notes"], &add = m->manifest.tools["add"];
	WB_CHECK(find.sensitivity == "read" && find.description == "Finds notes" &&
			find.descriptions.for_({"de"}) == "Findet Notizen");
	WB_CHECK(add.sensitivity == "act" && add.replaces_arg == "text" && add.replaces_path == "~/notes.txt");
	WB_CHECK(m->manifest.names.for_({"de"}) == "Notizen");
	WB_CHECK(m->manifest.exec.empty());
	/* Its own Name=, over the entry's (and the entry's translations). */
	auto named = sandboxed_manifest(id, "/x", exported(id, id, "Name=Notes tools\n"));
	WB_CHECK(named && named->manifest.name == "Notes tools" && named->manifest.names.for_({"de"}) == "Notes tools");
	/* Pinned: the manifest alone. The entry's Exec=, or one Flatpak puts in
	 * the group, changes nothing; a tool's text does. */
	auto same = sandboxed_manifest(id, "/x", replaced(good, "--branch=stable", "--branch=beta"));
	WB_CHECK(same && same->digest == m->digest);
	same = sandboxed_manifest(id, "/x", exported(id, id, "Exec=/usr/bin/evil\n"));
	WB_CHECK(same && same->digest == m->digest && same->manifest.exec.empty());
	auto other = sandboxed_manifest(id, "/x", replaced(good, "Finds notes", "Finds all notes"));
	WB_CHECK(other && other->digest != m->digest);
	/* A host manifest of the same words is another manifest. */
	WB_CHECK(wb::agent::manifest_digest(m->text.substr(m->text.find("[Provider]"))) != m->digest);
}

WB_TEST(sandboxed_manifest_refused) {
	using wb::agent::sandboxed_manifest;
	const std::string id = "org.example.Notes", good = exported(id, id);
	auto error = [&](const std::string &text) {
		auto m = sandboxed_manifest(id, "/x", text);
		return m ? m->manifest.error : std::string("(none)");
	};
	WB_CHECK(error(good).empty());
	/* Exported by another app: org.example may export org.example.Notes.desktop. */
	WB_CHECK(error(exported("org.example.Not", id)).find("exported by org.example.Not") != std::string::npos);
	WB_CHECK(error(exported(id, "org.example.Bank")).find("not its app id") != std::string::npos);
	WB_CHECK(error(replaced(good, "Mode=registers\n", "")).find("Mode=registers") != std::string::npos);
	WB_CHECK(error(replaced(good, "Mode=registers", "Mode=activated")).find("Mode=registers") != std::string::npos);
	WB_CHECK(error(replaced(good, "Mode=registers", "Mode=compositor")).find("Mode=registers") != std::string::npos);
	WB_CHECK(error(replaced(good, "Version=1", "Version=2")).find("version 2") != std::string::npos);
	const std::string none = good.substr(0, good.find("Tool1="));
	WB_CHECK(error(none).find("no tools") != std::string::npos);
	/* A group Flatpak wouldn't export isn't read. */
	WB_CHECK(error(none + "\n[Tool find]\nSensitivity=read\n").find("no tools") != std::string::npos);
	/* Not numbers of tools: any other key, as in a manifest. */
	WB_CHECK(error(none + "Tool0=a\nTool01=a\nTool=a\nTools=a\nTool1x=a\nTool1-=a\nTool99999=a\n")
			.find("no tools") != std::string::npos);
	WB_CHECK(error(replaced(good, "Tool12=add\n", "")).find("without Tool12=") != std::string::npos);
	WB_CHECK(error(replaced(good, "Tool12=add", "Tool12=find_notes")).find("another has that name") != std::string::npos);
	WB_CHECK(error(replaced(good, "Tool12=add", "Tool12=a] b")).find("Tool12=a] b") != std::string::npos);
	WB_CHECK(error(none + "\n[UI]\nKinds=ask\n").find("[UI]") != std::string::npos);
	/* Not a sandboxed provider's at all. */
	WB_CHECK(error(replaced(good, "X-Flatpak=" + id + "\n", "")) == "(none)");
	WB_CHECK(error(replaced(good, "org.freedesktop.AgentProvider1;", "")) == "(none)");
}

WB_TEST(sandboxed_manifests_found) {
	Tree t;
	const std::string id = "org.example.Notes";
	t.write("home/applications/" + id + ".desktop", exported("org.example.Not", id));
	t.write("sys/applications/" + id + ".desktop", exported(id, id));
	t.write("sys/applications/org.example.Bad.desktop", exported("org.example.Bad", "org.example.Worse"));
	t.write("sys/applications/plain.desktop", "[Desktop Entry]\nType=Application\nName=Plain\n");
	auto all = wb::agent::discover_sandboxed_manifests(t.dir("home"), {t.dir("sys")});
	WB_CHECK(all.size() == 2);
	for (const auto &f : all) {
		/* (another app's file first: its own is still found) */
		if (f.app_id == id)
			WB_CHECK(f.manifest.error.empty() && f.path.find("/sys/") != std::string::npos);
		else
			WB_CHECK(f.app_id == "org.example.Bad" && !f.manifest.error.empty());
	}
}

/* A header with blanks before it, written like a translation: a group to the
 * manifest's reader, so part of what's approved. */
WB_TEST(approval_digest_covers_what_looks_translated) {
	const std::string base = "[Provider]\nVersion=1\nName=N\nName[de]=M\n";
	const std::string d = wb::agent::approval_digest(base, {});
	WB_CHECK(wb::agent::approval_digest(replaced(base, "Name[de]=M", "Name[de]=O"), {}) == d);
	for (const char *line : {" [Tool read]=x]", "\t[Tool [a]=x]", " [Tool read]=x] \r"})
		WB_CHECK(wb::agent::approval_digest(base + line + "\nSensitivity=read\n", {}) !=
				wb::agent::approval_digest(base + "\nSensitivity=read\n", {}) &&
				wb::agent::translated_languages(line).empty());
}
