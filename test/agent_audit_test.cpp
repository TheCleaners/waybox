#include "wb_test.hpp"

#include <signal.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "../agent/audit.hpp"
#include "../agent/tunables.hpp"

using namespace wb;
using wb::agent::Audit;
using wb::agent::Tunables;

namespace {

struct Dir {
	std::string path;
	Dir() {
		char tmpl[] = "/tmp/wb-audit-XXXXXX";
		path = mkdtemp(tmpl);
	}
	~Dir() {
		std::string cmd = "rm -rf '" + path + "'";
		if (system(cmd.c_str()) != 0) {}
	}
};

std::vector<json::Value> lines(const std::string &file) {
	std::vector<json::Value> out;
	std::ifstream f(file);
	for (std::string l; std::getline(f, l);)
		if (auto v = json::parse(l))
			out.push_back(*v);
	return out;
}

mode_t mode_of(const std::string &p) {
	struct stat st;
	stat(p.c_str(), &st);
	return st.st_mode & 0777;
}

}  // namespace

WB_TEST(audit_lines_and_modes) {
	Dir d;
	std::string dir = d.path + "/state/agents/tools";
	Audit a(dir, Tunables{});
	WB_CHECK(a.ok());
	a.write(json::Object{{"event", "hub"}});
	a.write(json::Object{{"event", "call"}, {"call", "c-1"}}, true);
	auto got = lines(a.path());
	WB_CHECK(got.size() == 2 && got[0].str("event") == "hub" && got[1].str("call") == "c-1");
	WB_CHECK(got[0].get("v") != nullptr && got[0].str("time").size() == 24 &&
			got[0].str("time").back() == 'Z');
	WB_CHECK(mode_of(a.path()) == 0600 && mode_of(dir) == 0700);
}

WB_TEST(audit_appends_never_rewrites) {
	Dir d;
	{
		Audit a(d.path, Tunables{});
		a.write(json::Object{{"event", "first"}});
	}
	Audit again(d.path, Tunables{});
	again.write(json::Object{{"event", "second"}});
	auto got = lines(again.path());
	WB_CHECK(got.size() == 2 && got[0].str("event") == "first");
}

WB_TEST(audit_rotates) {
	Dir d;
	Tunables t;
	t.audit_rotate = 4096;
	t.audit_keep = 2;
	Audit a(d.path, t);
	for (int i = 0; i < 200; ++i)
		a.write(json::Object{{"event", "call"}, {"n", static_cast<double>(i)},
				{"pad", std::string(100, 'x')}});
	struct stat st;
	WB_CHECK(stat((d.path + "/audit.log.1").c_str(), &st) == 0);
	WB_CHECK(stat((d.path + "/audit.log.2").c_str(), &st) == 0);
	WB_CHECK(stat((d.path + "/audit.log.3").c_str(), &st) != 0);  /* (2 kept) */
	WB_CHECK(stat(a.path().c_str(), &st) == 0 && st.st_size <= 4096);
	/* The newest is in the current file. */
	auto got = lines(a.path());
	WB_CHECK(!got.empty() && *got.back().get("n")->number() == 199);
}

WB_TEST(audit_recovers_interrupted_intents) {
	Dir d;
	{
		Audit a(d.path, Tunables{});
		a.write(json::Object{{"event", "intent"}, {"call", "c-1"}, {"tool", "close_window"}}, true);
		a.write(json::Object{{"event", "intent"}, {"call", "c-2"}, {"tool", "run_command"}}, true);
		a.write(json::Object{{"event", "call"}, {"call", "c-2"}, {"outcome", "completed"}});
		/* (the hub crashes here: c-1 was dispatched, never answered) */
	}
	Audit after(d.path, Tunables{});
	WB_CHECK(after.recover() == 1);
	auto got = lines(after.path());
	const json::Value &last = got.back();
	WB_CHECK(last.str("call") == "c-1" && last.str("event") == "call" &&
			last.str("outcome") == "outcome-unknown" && last.str("tool") == "close_window");
	/* Recovered once only. */
	Audit again(d.path, Tunables{});
	WB_CHECK(again.recover() == 0);
}

WB_TEST(audit_recovers_across_rotation) {
	Dir d;
	Tunables t;
	t.audit_rotate = 4096;
	t.audit_keep = 3;
	{
		Audit a(d.path, t);
		a.write(json::Object{{"event", "intent"}, {"call", "c-long"}, {"tool", "run_command"}}, true);
		/* Other calls go on: the intent ends up in audit.log.1 or .2. */
		for (int i = 0; i < 60; ++i)
			a.write(json::Object{{"event", "call"}, {"call", "c-" + std::to_string(i)},
					{"pad", std::string(100, 'x')}});
		struct stat st;
		WB_CHECK(stat((d.path + "/audit.log.1").c_str(), &st) == 0);
		/* (the hub crashes: c-long never answered) */
	}
	Audit after(d.path, t);
	WB_CHECK(after.recover() == 1);
	auto got = lines(after.path());
	WB_CHECK(!got.empty() && got.back().str("call") == "c-long" &&
			got.back().str("outcome") == "outcome-unknown");
}

WB_TEST(audit_write_reports_failure) {
	Dir d;
	Audit a(d.path, Tunables{});
	WB_CHECK(a.write(json::Object{{"event", "hub"}}, true));
	/* A full disk, as the file-size limit makes one: the write fails, and
	 * says so (the signal it would raise ignored). */
	struct rlimit old;
	getrlimit(RLIMIT_FSIZE, &old);
	signal(SIGXFSZ, SIG_IGN);
	struct stat st;
	stat(a.path().c_str(), &st);
	struct rlimit small = {static_cast<rlim_t>(st.st_size) + 10, old.rlim_max};
	setrlimit(RLIMIT_FSIZE, &small);
	bool wrote = a.write(json::Object{{"event", "intent"}, {"pad", std::string(200, 'x')}}, true);
	setrlimit(RLIMIT_FSIZE, &old);
	signal(SIGXFSZ, SIG_DFL);
	WB_CHECK(!wrote && !a.error().empty());
	/* No audit file at all: nothing written, said so. */
	Audit none("/proc/no/such/dir", Tunables{});
	WB_CHECK(!none.ok() && !none.write(json::Object{{"event", "hub"}}));
}

WB_TEST(audit_args_redacted_and_cut) {
	Dir d;
	Tunables t;
	t.audit_cut = 10;
	Audit a(d.path, t);
	json::Value args = json::Object{
		{"password", "hunter2"},
		{"text", "0123456789abcdef"},
		{"nested", json::Object{{"password", "x"}, {"ok", "fine"}}},
		{"list", json::Array{"short", "0123456789xyz"}},
		{"n", 5.0},
	};
	json::Value got = a.audit_args(args, {"password"});
	WB_CHECK(got.str("password") == "<redacted>");
	WB_CHECK(got.get("nested")->str("password") == "<redacted>" && got.get("nested")->str("ok") == "fine");
	const json::Value *cut = got.get("text");
	WB_CHECK(cut->get("cut") != nullptr && *cut->get("length")->number() == 16 &&
			cut->str("start") == "0123456789");
	WB_CHECK(got.get("list")->array()->at(0).string() && *got.get("list")->array()->at(1).get("length")->number() == 13);
	WB_CHECK(*got.get("n")->number() == 5);
	/* Never cut inside a character. */
	json::Value utf = a.audit_args(json::Value("ééééééééé"), {});
	WB_CHECK(utf.str("start") == "ééééé");
}

WB_TEST(audit_text_redacted) {
	/* A provider's error text may echo its arguments: their secrets
	 * redacted in it, wherever, however often, the rest kept. */
	json::Value args = json::Object{
		{"password", "hunter2"},
		{"user", "sam"},
		{"nested", json::Object{{"token", json::Array{"tok-abc", "tok-abcdef"}}, {"pin", 4711.0}}},
		{"quoted", json::Object{{"password", "say \"hi\""}}},
		{"empty", json::Object{{"password", ""}}},
		{"accounts", json::Array{json::Object{{"password", "in-a-list"}}}},
	};
	std::unordered_set<std::string> secrets{"password", "token", "pin"};
	WB_CHECK(Audit::audit_text("bad password hunter2 for sam (hunter2)", args, secrets) ==
			"bad password <redacted> for sam (<redacted>)");
	/* Nested, in lists, numbers; a secret that holds another: whole. */
	WB_CHECK(Audit::audit_text("tokens tok-abcdef, tok-abc; pin 4711", args, secrets) ==
			"tokens <redacted>, <redacted>; pin <redacted>");
	WB_CHECK(Audit::audit_text("account in-a-list", args, secrets) == "account <redacted>");
	/* As is, or escaped as JSON writes it. */
	WB_CHECK(Audit::audit_text("got say \"hi\" and {\"p\":\"say \\\"hi\\\"\"}", args, secrets) ==
			"got <redacted> and {\"p\":\"<redacted>\"}");
	/* At the very start and end; nothing secret: kept as it is. */
	WB_CHECK(Audit::audit_text("hunter2", args, secrets) == "<redacted>");
	WB_CHECK(Audit::audit_text("hunter", args, secrets) == "hunter");
	WB_CHECK(Audit::audit_text("for sam", args, secrets) == "for sam");
	WB_CHECK(Audit::audit_text("", args, secrets).empty());
	WB_CHECK(Audit::audit_text("hunter2", args, {}) == "hunter2");
	WB_CHECK(Audit::audit_text("hunter2", json::Value("hunter2"), secrets) == "hunter2");
}

WB_TEST(audit_keeps_in_full) {
	Dir d;
	Tunables t;
	t.audit_keep_max = 4096;
	Audit a(d.path, t);
	std::string name = a.keep("c-1-2", "{\"command\":\"long\"}");
	WB_CHECK(name == "audit.d/c-1-2");
	std::ifstream f(d.path + "/" + name);
	std::string got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
	WB_CHECK(got == "{\"command\":\"long\"}");
	WB_CHECK(mode_of(d.path + "/" + name) == 0600 && mode_of(d.path + "/audit.d") == 0700);
	/* Never over another's: a name taken gets a suffix. */
	WB_CHECK(a.keep("c-1-2", "x") == "audit.d/c-1-2.2");
	/* Past AuditKeepMax, or a name not its own: not kept. */
	WB_CHECK(a.keep("c-3", std::string(4097, 'x')).empty());
	WB_CHECK(a.keep("c-3", std::string(4096, 'x')) == "audit.d/c-3");
	WB_CHECK(a.keep("../x", "y").empty() && a.keep(".x", "y").empty() && a.keep("", "y").empty());
}

WB_TEST(audit_kept_rotate_with_it) {
	/* What the oldest log names goes with it; what newer ones name stays. */
	Dir d;
	Tunables t;
	t.audit_rotate = 4096;
	t.audit_keep = 1;
	Audit a(d.path, t);
	std::string old = a.keep("c-old", "old");
	a.write(json::Object{{"event", "call"}, {"kept", json::Object{{"file", old}}}});
	/* (a name not of its own making is never removed) */
	{
		std::ofstream precious(d.path + "/precious");
		precious << "x";
	}
	for (const char *other : {"precious", "audit.d/../precious", "audit.d/", "audit.d/.."})
		a.write(json::Object{{"event", "call"}, {"kept", json::Object{{"file", other}}}});
	/* Lines until the log rotates, once. */
	auto pad = [&] {
		struct stat now;
		off_t last = 0;
		for (int i = 0; i < 100; ++i) {
			a.write(json::Object{{"event", "call"}, {"pad", std::string(100, 'x')}});
			if (stat(a.path().c_str(), &now) == 0 && now.st_size < last)
				return;
			last = now.st_size;
		}
	};
	pad();  /* (the first file becomes audit.log.1) */
	std::string newer = a.keep("c-new", "new");
	a.write(json::Object{{"event", "call"}, {"kept", json::Object{{"file", newer}}}});
	struct stat st;
	WB_CHECK(stat((d.path + "/" + old).c_str(), &st) == 0);
	pad();  /* (audit.log.1, which names c-old, dropped) */
	WB_CHECK(stat((d.path + "/" + old).c_str(), &st) != 0);
	WB_CHECK(stat((d.path + "/" + newer).c_str(), &st) == 0);
	WB_CHECK(stat((d.path + "/precious").c_str(), &st) == 0);
	WB_CHECK(stat((d.path + "/audit.d").c_str(), &st) == 0);
}

WB_TEST(audit_refuses_a_link) {
	Dir d;
	std::string target = d.path + "/elsewhere";
	{
		std::ofstream(target) << "";
	}
	if (symlink(target.c_str(), (d.path + "/audit.log").c_str()) != 0)
		return;
	Audit a(d.path, Tunables{});
	WB_CHECK(!a.ok());
}

namespace {

std::string raw(const std::string &file) {
	std::ifstream f(file);
	return {std::istreambuf_iterator<char>(f), {}};
}

}  // namespace

WB_TEST(audit_goes_on_after_half_a_line) {
	Dir d;
	std::string path;
	{
		Audit a(d.path, Tunables{});
		a.write(json::Object{{"event", "intent"}, {"call", "c-1"}}, true);
		path = a.path();
	}
	/* (a crash inside a line) */
	std::ofstream(path, std::ios::app) << R"({"event":"call","ca)";
	{
		Audit a(d.path, Tunables{});
		a.write(json::Object{{"event", "intent"}, {"call", "c-2"}}, true);
		a.write(json::Object{{"event", "hub"}});
	}
	auto got = lines(path);
	WB_CHECK(got.size() == 3 && got[1].str("call") == "c-2" && got[2].str("event") == "hub");
	WB_CHECK(raw(path).find("\n\n") == std::string::npos);
	Audit after(d.path, Tunables{});
	WB_CHECK(after.recover() == 2);
	/* A whole file is only added to. */
	WB_CHECK(raw(path).find("\n\n") == std::string::npos);
}

WB_TEST(audit_takes_back_half_a_line) {
	Dir d;
	Audit a(d.path, Tunables{});
	a.write(json::Object{{"event", "first"}});
	const std::string before = raw(a.path());
	/* A write that stops partway (a full disk; here, the most a file may
	 * hold): nothing of it stays, and the next line is whole. */
	struct sigaction ignore {}, old {};
	ignore.sa_handler = SIG_IGN;
	sigaction(SIGXFSZ, &ignore, &old);
	struct rlimit was {};
	getrlimit(RLIMIT_FSIZE, &was);
	struct rlimit low = was;
	low.rlim_cur = before.size() + 10;
	setrlimit(RLIMIT_FSIZE, &low);
	const bool wrote = a.write(json::Object{{"event", "second"}});
	setrlimit(RLIMIT_FSIZE, &was);
	sigaction(SIGXFSZ, &old, nullptr);
	WB_CHECK(!wrote && !a.error().empty() && raw(a.path()) == before);
	WB_CHECK(a.write(json::Object{{"event", "third"}}));
	auto got = lines(a.path());
	WB_CHECK(got.size() == 2 && got[1].str("event") == "third");
}
