#include "wb_test.hpp"

#include "../agent/portal_identity.hpp"
#include "../agent/portal_sessions.hpp"
#include "waybox/platform.hpp"
#include "waybox/unique_fd.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace wb::agent;

namespace {

/* A pidfd for `pid`, where the system has them (-1 elsewhere). */
int open_pidfd(pid_t pid) {
#if defined(__linux__) && defined(SYS_pidfd_open)
	return static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
#elif defined(__FreeBSD__) || defined(__DragonFly__) || defined(__NetBSD__)
	(void)pid;
	return -1;
#else
	WB_PLATFORM_FALLBACK("pidfds in the portal's test");
	(void)pid;
	return -1;
#endif
}

}  // namespace

WB_TEST(portal_app_ids_are_reverse_dns) {
	WB_CHECK(portal_valid_app_id("org.example.App"));
	WB_CHECK(portal_valid_app_id("org.example.App_2-x"));
	WB_CHECK(!portal_valid_app_id("example"));
	/* (two parts: not a Flatpak's, and what a Snap is known by) */
	WB_CHECK(!portal_valid_app_id("org.example"));
	WB_CHECK(!portal_valid_app_id("snap.firefox"));
	WB_CHECK(!portal_valid_app_id("org..example"));
	WB_CHECK(!portal_valid_app_id(".org.example"));
	WB_CHECK(!portal_valid_app_id("org.example."));
	WB_CHECK(!portal_valid_app_id("org.2example"));
	WB_CHECK(!portal_valid_app_id("org.exa mple"));
	WB_CHECK(!portal_valid_app_id("org.example/App"));
	WB_CHECK(!portal_valid_app_id(""));
	WB_CHECK(!portal_valid_app_id("org." + std::string(260, 'a')));
}

WB_TEST(portal_reads_a_flatpaks_app) {
	WB_CHECK(flatpak_app_id("[Application]\nname=org.example.App\nruntime=runtime/x\n[Instance]\ninstance-id=1\n") ==
			"org.example.App");
	/* (a runtime run on its own: no app) */
	WB_CHECK(!flatpak_app_id("[Runtime]\nname=org.freedesktop.Platform\n"));
	WB_CHECK(!flatpak_app_id("[Application]\nname=org.example.App\n[Runtime]\nname=org.freedesktop.Platform\n"));
	WB_CHECK(!flatpak_app_id("[Application]\nname=not-an-app-id\n"));
	WB_CHECK(!flatpak_app_id("[Application]\nruntime=x\n"));
	WB_CHECK(!flatpak_app_id("[Other]\nname=org.example.App\n"));
	WB_CHECK(!flatpak_app_id(""));
}

WB_TEST(portal_reads_a_snaps_label) {
	WB_CHECK(snap_app_id("snap.firefox.firefox (enforce)") == "snap.firefox");
	WB_CHECK(snap_app_id(std::string("snap.firefox.firefox (enforce)") + '\0') == "snap.firefox");
	WB_CHECK(snap_app_id("snap.firefox_beta.firefox (enforce)") == "snap.firefox_beta");
	WB_CHECK(snap_app_id("snap.my-app.hook.configure (enforce)") == "snap.my-app");
	/* (not enforced: a devmode snap's, which could take another's) */
	WB_CHECK(!snap_app_id("snap.firefox.firefox (complain)"));
	WB_CHECK(!snap_app_id("snap.firefox.firefox"));
	WB_CHECK(!snap_app_id("snap.firefox.firefox (kill)"));
	WB_CHECK(!snap_app_id("snap.firefox.firefox (audit)"));
	WB_CHECK(!snap_app_id("other.firefox.firefox (enforce)"));
	WB_CHECK(!snap_app_id("abcdefirefox.app (enforce)"));
	WB_CHECK(!snap_app_id("unconfined"));
	WB_CHECK(!snap_app_id("/usr/bin/foo (enforce)"));
	WB_CHECK(!snap_app_id("snapx.firefox.firefox (enforce)"));
	WB_CHECK(!snap_app_id("snap.firefox (enforce)"));
	WB_CHECK(!snap_app_id("snap.firefox. (enforce)"));
	WB_CHECK(!snap_app_id("snap.firefox.a//&snap.other.b (enforce)"));
	WB_CHECK(!snap_app_id("snap.Firefox.firefox (enforce)"));
	WB_CHECK(!snap_app_id("snap.-x.app (enforce)"));
	WB_CHECK(!snap_app_id("snap.123.app (enforce)"));
	WB_CHECK(!snap_app_id("snap.x_.app (enforce)"));
	WB_CHECK(!snap_app_id("snap.x_abcdefghijk.app (enforce)"));
	WB_CHECK(!snap_app_id("snap.a b.app (enforce)"));
	WB_CHECK(!snap_app_id("unconfined_u:unconfined_r:unconfined_t:s0"));
}

WB_TEST(portal_knows_only_sandboxed_apps_for_certain) {
	std::string why;
	uid_t me = getuid();
	/* Another user's, or nobody's: refused before anything else. */
	WB_CHECK(!app_of(BusCreds{me + 1, -1, std::nullopt}, me, &why) && why == "another user's");
	WB_CHECK(!app_of(BusCreds{std::nullopt, -1, std::nullopt}, me, &why) && why.find("whose") != std::string::npos);
	/* No process handle from the bus: nothing is known for certain. */
	WB_CHECK(!app_of(BusCreds{me, -1, "snap.x.y (enforce)"}, me, &why) &&
			why.find("gives no process handle") != std::string::npos);
	/* Not a pidfd at all. */
	wb::UniqueFd null{open("/dev/null", O_RDONLY | O_CLOEXEC)};
	WB_CHECK(pid_of_pidfd(null.get()) == 0);
	WB_CHECK(!app_of(BusCreds{me, null.get(), std::nullopt}, me, &why) &&
			why.find("isn't a process handle") != std::string::npos);
	wb::UniqueFd self{open_pidfd(getpid())};
	if (!self)
		return;  /* (no pidfds here: the rest can't be seen) */
	WB_CHECK(pid_of_pidfd(self.get()) == getpid());
	/* This process: the host's, no Flatpak, no label: refused. */
	WB_CHECK(!app_of(BusCreds{me, self.get(), std::nullopt}, me, &why) &&
			why.find("not sandboxed") != std::string::npos);
	WB_CHECK(!app_of(BusCreds{me, self.get(), "unconfined"}, me, &why) &&
			why.find("not sandboxed") != std::string::npos);
	WB_CHECK(!app_of(BusCreds{me, self.get(), "snap.firefox.firefox (complain)"}, me, &why));
	/* A Snap's label, from the bus (which the app can't set). */
	auto snap = app_of(BusCreds{me, self.get(), "snap.firefox.firefox (enforce)"}, me, &why);
	WB_CHECK(snap && snap->app_id == "snap.firefox" && snap->kind == AppIdentity::Kind::Snap);
	/* A process that ended: its pidfd says so, never a reused pid. */
	pid_t child = fork();
	if (child == 0)
		_exit(0);
	wb::UniqueFd dead{open_pidfd(child)};
	int status = 0;
	waitpid(child, &status, 0);
	WB_CHECK(dead && pid_of_pidfd(dead.get()) == -1);
	WB_CHECK(!app_of(BusCreds{me, dead.get(), "snap.firefox.firefox (enforce)"}, me, &why) &&
			why.find("ended") != std::string::npos);
}

WB_TEST(portal_reads_the_flatpak_info_of_the_process_it_names) {
	std::string why;
	uid_t me = getuid();
	pid_t child = fork();
	if (child == 0) {
		pause();
		_exit(0);
	}
	wb::UniqueFd pidfd{open_pidfd(child)};
	if (!pidfd) {
		kill(child, SIGKILL);
		waitpid(child, nullptr, 0);
		return;  /* (no pidfds here) */
	}
	BusCreds creds{me, pidfd.get(), std::nullopt};
	auto info = [](std::string text) {
		return [text](pid_t, bool *host, std::string *) {
			*host = false;
			return std::optional<std::string>(text);
		};
	};
	pid_t seen = 0;
	auto flatpak = app_of(creds, me, &why, [&](pid_t pid, bool *host, std::string *w) {
		seen = pid;
		return info("[Application]\nname=org.example.App\n")(pid, host, w);
	});
	WB_CHECK(seen == child);
	WB_CHECK(flatpak && flatpak->app_id == "org.example.App" && flatpak->kind == AppIdentity::Kind::Flatpak);
	WB_CHECK(!app_of(creds, me, &why, info("[Runtime]\nname=org.freedesktop.Platform\n")) &&
			why.find("names no app") != std::string::npos);
	/* Its root unreadable (not "no file"): refused, even with a Snap's
	 * label, never taken for the host. */
	auto unreadable = [](pid_t, bool *host, std::string *w) {
		*host = false;
		*w = "its root can't be opened";
		return std::optional<std::string>();
	};
	creds.label = "snap.firefox.firefox (enforce)";
	WB_CHECK(!app_of(creds, me, &why, unreadable) && why == "its root can't be opened");
	/* The process ends while its file is read: what was read could be
	 * another's (its pid reused), so refused. */
	creds.label.reset();
	auto dies = [&](pid_t pid, bool *host, std::string *w) {
		kill(child, SIGKILL);
		waitpid(child, nullptr, 0);
		return info("[Application]\nname=org.example.App\n")(pid, host, w);
	};
	WB_CHECK(!app_of(creds, me, &why, dies) && why.find("ended while") != std::string::npos);
}

WB_TEST(portal_asks_about_an_app_at_most_so_often) {
	PortalSessions ss(4);
	int64_t t = 1'000'000'000;
	WB_CHECK(ss.may_ask("org.example.App", t, 2));
	WB_CHECK(ss.may_ask("org.example.App", t + 1, 2));
	WB_CHECK(!ss.may_ask("org.example.App", t + 2, 2));
	/* (each app its own count) */
	WB_CHECK(ss.may_ask("org.example.Other", t + 2, 2));
	/* A minute after the first: one more. */
	WB_CHECK(!ss.may_ask("org.example.App", t + 59'999'999, 2));
	WB_CHECK(ss.may_ask("org.example.App", t + 60'000'000, 2));
	WB_CHECK(!ss.may_ask("org.example.App", t + 60'000'000, 2));
	WB_CHECK(!ss.may_ask("org.example.Any", t, 0));
}

WB_TEST(portal_object_paths) {
	WB_CHECK(portal_object_path("session", ":1.42", "abc_1") == "/org/freedesktop/portal/desktop/session/1_42/abc_1");
	WB_CHECK(portal_object_path("request", ":1.2", "t") == "/org/freedesktop/portal/desktop/request/1_2/t");
	WB_CHECK(!portal_object_path("session", "org.example.Name", "t"));
	WB_CHECK(!portal_object_path("session", ":", "t"));
	WB_CHECK(!portal_object_path("session", ":1.2", ""));
	WB_CHECK(!portal_object_path("session", ":1.2", "a-b"));
	WB_CHECK(!portal_object_path("session", ":1.2", "a/b"));
	WB_CHECK(!portal_object_path("session", ":1.2", std::string(65, 'a')));
	WB_CHECK(portal_object_path("session", ":1.2", std::string(64, 'a')).has_value());
}

WB_TEST(portal_roles) {
	WB_CHECK(portal_role("agent") == PortalRole::Agent);
	WB_CHECK(portal_role("provider") == PortalRole::Provider);
	WB_CHECK(!portal_role("Agent"));
	WB_CHECK(!portal_role(""));
	WB_CHECK(std::string(portal_role_name(PortalRole::Agent)) == "agent");
	WB_CHECK(std::string(portal_role_name(PortalRole::Provider)) == "provider");
}

WB_TEST(portal_sessions_belong_to_their_sender) {
	PortalSessions ss(2);
	std::string why;
	PortalSession *s = ss.create("/s/1", ":1.5", "org.example.App", &why);
	WB_CHECK(s != nullptr && s->state == PortalSession::State::Created && s->role == PortalRole::None);
	WB_CHECK(ss.create("/s/1", ":1.5", "org.example.App", &why) == nullptr);
	/* Another connection, even of the same app: refused. */
	WB_CHECK(ss.owned("/s/1", ":1.6", &why) == nullptr && why == "another connection's session");
	WB_CHECK(ss.owned("/s/9", ":1.5", &why) == nullptr && why == "no such session");
	WB_CHECK(ss.owned("/s/1", ":1.5", &why) == s);
	/* At most per_sender each connection. */
	WB_CHECK(ss.create("/s/2", ":1.5", "org.example.App", &why) != nullptr);
	WB_CHECK(ss.create("/s/3", ":1.5", "org.example.App", &why) == nullptr &&
			why.find("too many") != std::string::npos);
	WB_CHECK(ss.create("/s/4", ":1.6", "org.example.Other", &why) != nullptr);
	WB_CHECK(ss.size() == 3);
}

WB_TEST(portal_sessions_have_one_role) {
	PortalSessions ss(4);
	std::string why;
	PortalSession *s = ss.create("/s/1", ":1.5", "org.example.App", &why);
	WB_CHECK(!ss.begin_start(*s, PortalRole::None, &why));
	WB_CHECK(s->state == PortalSession::State::Created);
	/* Not started: no socket. */
	WB_CHECK(!PortalSessions::may_connect(*s, PortalRole::Agent, false, &why) &&
			why.find("not started") != std::string::npos);
	WB_CHECK(ss.begin_start(*s, PortalRole::Agent, &why));
	WB_CHECK(s->role == PortalRole::Agent && s->state == PortalSession::State::Starting);
	/* Started again, as either role: refused, the role kept. */
	WB_CHECK(!ss.begin_start(*s, PortalRole::Agent, &why) && why.find("started already") != std::string::npos);
	WB_CHECK(!ss.begin_start(*s, PortalRole::Provider, &why) && why.find("fixed: agent") != std::string::npos);
	WB_CHECK(s->role == PortalRole::Agent);
	/* Still waiting for the user: no socket. */
	WB_CHECK(!PortalSessions::may_connect(*s, PortalRole::Agent, false, &why));
	PortalSessions::started(*s, "safe", "b-123");
	WB_CHECK(s->state == PortalSession::State::Started && s->profile == "safe" && s->binding == "b-123");
	WB_CHECK(!ss.begin_start(*s, PortalRole::Agent, &why));
	/* Its own role's socket only, one open at a time. */
	WB_CHECK(PortalSessions::may_connect(*s, PortalRole::Agent, false, &why));
	WB_CHECK(!PortalSessions::may_connect(*s, PortalRole::Provider, false, &why) &&
			why.find("role is agent") != std::string::npos);
	s->conn = 7;
	WB_CHECK(!PortalSessions::may_connect(*s, PortalRole::Agent, true, &why) &&
			why.find("open already") != std::string::npos);
	WB_CHECK(PortalSessions::may_connect(*s, PortalRole::Agent, false, &why));
	/* Refused by the user: unusable. */
	PortalSession *t = ss.create("/s/2", ":1.5", "org.example.App", &why);
	WB_CHECK(ss.begin_start(*t, PortalRole::Agent, &why));
	PortalSessions::refused(*t);
	WB_CHECK(!ss.begin_start(*t, PortalRole::Agent, &why));
	WB_CHECK(!PortalSessions::may_connect(*t, PortalRole::Agent, false, &why));
	/* A provider's session: no agent socket. */
	PortalSession *p = ss.create("/s/3", ":1.5", "org.example.App", &why);
	WB_CHECK(ss.begin_start(*p, PortalRole::Provider, &why));
	PortalSessions::started(*p, "safe", "");
	WB_CHECK(!PortalSessions::may_connect(*p, PortalRole::Agent, false, &why));
	WB_CHECK(PortalSessions::may_connect(*p, PortalRole::Provider, false, &why));
}

WB_TEST(portal_sessions_end_with_their_connection_or_binding) {
	PortalSessions ss(4);
	std::string why;
	ss.create("/s/1", ":1.5", "org.example.App", &why);
	ss.create("/s/2", ":1.5", "org.example.App", &why);
	PortalSession *o = ss.create("/s/3", ":1.6", "org.example.Other", &why);
	PortalSessions::started(*ss.find("/s/2"), "safe", "b-1");
	PortalSessions::started(*o, "safe", "b-2");
	auto gone = ss.end_binding("b-1");
	WB_CHECK(gone.size() == 1 && gone[0].handle == "/s/2");
	WB_CHECK(ss.end_binding("").empty());
	WB_CHECK(ss.size() == 2);
	gone = ss.end_sender(":1.5");
	WB_CHECK(gone.size() == 1 && gone[0].handle == "/s/1");
	WB_CHECK(ss.find("/s/1") == nullptr && ss.find("/s/3") != nullptr);
	auto e = ss.end("/s/3");
	WB_CHECK(e && e->app_id == "org.example.Other");
	WB_CHECK(!ss.end("/s/3"));
	WB_CHECK(ss.size() == 0 && ss.all().empty());
}

WB_TEST(portal_provider_tools_shown_once_a_session) {
	PortalSessions ss(8);
	std::string why;
	auto started = [&](const char *handle, const char *app, PortalRole role, bool answered) {
		PortalSession *s = ss.create(handle, ":1.5", app, &why);
		WB_CHECK(ss.begin_start(*s, role, &why));
		PortalSessions::started(*s, "safe", "");
		s->answered = answered;
		return s;
	};
	/* The user's own yes: shown once. */
	PortalSession *s = started("/s/1", "org.example.App", PortalRole::Provider, true);
	WB_CHECK(ss.may_review(*s, false, 1'000'000, 3));
	WB_CHECK(!ss.may_review(*s, false, 2'000'000, 3));
	WB_CHECK(!ss.may_review(*s, true, 2'000'000, 3));
	/* A remembered answer: only for a manifest they approved already. */
	PortalSession *r = started("/s/2", "org.example.App", PortalRole::Provider, false);
	WB_CHECK(!ss.may_review(*r, false, 3'000'000, 3));
	WB_CHECK(ss.may_review(*r, true, 3'000'000, 3));
	/* The app's questions, all counted: at most so many a minute. */
	PortalSession *q = started("/s/3", "org.example.App", PortalRole::Provider, true);
	WB_CHECK(!ss.may_review(*q, false, 4'000'000, 2));
	WB_CHECK(!q->reviewed && ss.may_review(*q, false, 70'000'000, 2));
	/* Never an agent's session, nor one not started. */
	PortalSession *a = started("/s/4", "org.example.Other", PortalRole::Agent, true);
	WB_CHECK(!ss.may_review(*a, true, 80'000'000, 3));
	PortalSession *n = ss.create("/s/5", ":1.5", "org.example.Third", &why);
	WB_CHECK(ss.begin_start(*n, PortalRole::Provider, &why));
	n->answered = true;
	WB_CHECK(!ss.may_review(*n, true, 80'000'000, 3));
}
