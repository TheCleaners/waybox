/* Commands watched for a failure to start (command_watch.hpp): real
 * processes, both ways of having their status. */
#include "wb_test.hpp"

#include "waybox/command_watch.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

using namespace std::chrono_literals;
using Kind = wb::CommandFailure::Kind;
using Via = wb::CommandWatch::Via;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::array kWays{Via::Sibling, Via::Helper};

struct Run {
	wb::CommandWatch watch;
	int told = 0;
	std::optional<wb::CommandFailure> failure;

	Run(const std::string &command, Via via) {
		watch.run(command, [this](const wb::CommandFailure &f) {
			++told;
			failure = f;
		}, via);
	}
	/* reap(), as SIGCHLD would, until all have ended or `limit`. */
	bool ended(std::chrono::milliseconds limit = 10s) {
		for (auto until = Clock::now() + limit; Clock::now() < until; usleep(5000)) {
			watch.reap();
			if (watch.running() == 0)
				return true;
		}
		return false;
	}
};

/* A folder for a test's files, removed with it. */
struct TempDir {
	std::filesystem::path path;
	TempDir() {
		std::string t = (std::filesystem::temp_directory_path() / "wb-cmdwatch-XXXXXX").string();
		path = mkdtemp(t.data());
	}
	~TempDir() {
		std::error_code ec;
		std::filesystem::remove_all(path, ec);
	}
};

bool no_children_left() {
	return waitpid(-1, nullptr, WNOHANG) < 0 && errno == ECHILD;
}

}  // namespace

WB_TEST(command_failure_by_status_and_time) {
	auto after = [](const char *script, std::chrono::milliseconds ran) {
		return wb::command_failure(std::system(script), ran);
	};
	WB_CHECK(after("exit 127", 10ms) == wb::CommandFailure{Kind::NotFound});
	WB_CHECK(after("exit 126", 10ms) == wb::CommandFailure{Kind::NotExecutable});
	WB_CHECK(after("kill -SEGV $$", 10ms) == wb::CommandFailure{Kind::Crashed, SIGSEGV});
	WB_CHECK(after("kill -ABRT $$", 10ms) == wb::CommandFailure{Kind::Crashed, SIGABRT});
	const std::string by_shell = "exit " + std::to_string(128 + SIGSEGV);
	WB_CHECK(after(by_shell.c_str(), 10ms) == wb::CommandFailure{Kind::Crashed, SIGSEGV});
	/* Not certain: a cancelled launcher, a search with no match; ended by
	 * someone. */
	for (const char *script : {"exit 0", "exit 1", "exit 2", "exit 125", "exit 128", "exit 255",
			"kill -TERM $$", "kill -KILL $$", "kill -INT $$", "kill -HUP $$", "exit 143", "exit 137"})
		WB_CHECK(!after(script, 10ms));
	/* Not right away: a terminal gives its shell's last status. */
	WB_CHECK(after("exit 127", wb::kRightAway - 1ms).has_value());
	WB_CHECK(!after("exit 127", wb::kRightAway));
	WB_CHECK(!after("kill -SEGV $$", wb::kRightAway));
}

WB_TEST(command_watch_failures) {
	const std::pair<const char *, wb::CommandFailure> cases[] = {
		{"wb-no-such-program --token=x", {Kind::NotFound}},
		{"/etc/passwd", {Kind::NotExecutable}},
		{"kill -SEGV $$", {Kind::Crashed, SIGSEGV}},
		{"sh -c 'kill -ABRT $$'; exit $?", {Kind::Crashed, SIGABRT}},
		/* Compounds, and the last job in the background. */
		{"cd / && wb-no-such-program", {Kind::NotFound}},
		{"true | wb-no-such-program", {Kind::NotFound}},
		{"wb-no-such-program &", {Kind::NotFound}},
		{"cd / && wb-no-such-program >/dev/null 2>&1 & ", {Kind::NotFound}},
	};
	for (Via via : kWays)
		for (const auto &[command, failure] : cases) {
			Run r(command, via);
			WB_CHECK(r.ended());
			if (r.failure != failure)
				std::fprintf(stderr, "  %s\n", command);
			WB_CHECK(r.failure == failure);
			r.watch.reap();
			WB_CHECK(r.told == 1);
			WB_CHECK(no_children_left());
		}
}

WB_TEST(command_watch_not_failures) {
	for (Via via : kWays)
		for (const char *command : {"true", "exit 1", "echo cancelled >&2; exit 1", "kill -TERM $$",
				"wb-no-such-program || true", "true &", "exit 1 &", "", "true # a &",
				"set -u; true # a &"}) {
			Run r(command, via);
			WB_CHECK(r.ended());
			if (r.told != 0)
				std::fprintf(stderr, "  %s\n", command);
			WB_CHECK(r.told == 0);
			WB_CHECK(no_children_left());
		}
}

WB_TEST(command_watch_not_started) {
	/* No descriptor left for the pipe: told at once. */
	struct rlimit was;
	WB_CHECK(getrlimit(RLIMIT_NOFILE, &was) == 0);
	struct rlimit none = was;
	none.rlim_cur = 0;
	WB_CHECK(setrlimit(RLIMIT_NOFILE, &none) == 0);
	Run r("true", Via::Sibling);
	setrlimit(RLIMIT_NOFILE, &was);
	WB_CHECK(r.told == 1 && r.failure == wb::CommandFailure{Kind::NotStarted, EMFILE});
	WB_CHECK(r.watch.running() == 0);
}

/* One that runs on isn't told, nor waited for, nor ended; the helper goes
 * and leaves it. */
WB_TEST(command_watch_runs_on) {
	TempDir dir;
	for (Via via : kWays) {
		const auto pid_file = dir.path / (via == Via::Sibling ? "a" : "b");
		const auto t0 = Clock::now();
		Run r("echo $$ > " + pid_file.string() + ".new; mv " + pid_file.string() + ".new " +
				pid_file.string() + "; exec sleep 30", via);
		WB_CHECK(Clock::now() - t0 < 1500ms);
		pid_t pid = 0;
		for (int i = 0; i < 1000 && pid == 0; ++i, usleep(5000))
			std::ifstream(pid_file) >> pid;
		WB_CHECK(pid > 1);
		if (pid <= 1)
			return;
#if defined(__linux__)
		const bool helper = via == Via::Helper;
#else
		const bool helper = true;  /* (there's no other way) */
#endif
		const bool ended = r.ended(wb::kRightAway + (helper ? 8s : 200ms));
		WB_CHECK(ended == helper);
		WB_CHECK(kill(pid, 0) == 0);
		kill(pid, SIGTERM);
		WB_CHECK(r.ended());
		WB_CHECK(r.told == 0);
		WB_CHECK(no_children_left());
	}
}

/* Its own session and group, whose leader is another process, gone; no
 * signal blocked, whatever this process blocks; no descriptor more. */
WB_TEST(command_watch_inherits_as_before) {
	TempDir dir;
	sigset_t block, before;
	sigemptyset(&block);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGCHLD);
	sigprocmask(SIG_BLOCK, &block, &before);
	const std::string out = (dir.path / "out").string();
#if defined(__linux__)
	/* (not ps: busybox's has no -p) */
	const std::string ids = "sed 's/ (.*) [^ ]* [^ ]*//' /proc/$$/stat";
#else
	const std::string ids = "ps -o pid= -o pgid= -o sid= -p $$";
#endif
	Run r(ids + " > " + out + "; for f in 3 4 5 6 7 8 9; do "
			"{ true >&$f; } 2>/dev/null && echo $f >> " + out + ".fds; done; "
			"grep SigBlk /proc/self/status > " + out + ".mask", Via::Sibling);
	/* (what this process has open and passes on, as any command gets) */
	std::string passed;
	for (int fd = 3; fd <= 9; ++fd)
		if (const int flags = fcntl(fd, F_GETFD); flags >= 0 && (flags & FD_CLOEXEC) == 0 &&
				(fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDONLY)
			passed += std::to_string(fd) + "\n";
	WB_CHECK(r.ended());
	sigprocmask(SIG_SETMASK, &before, nullptr);
	pid_t pid = 0, pgid = 0, sid = 0;
	std::ifstream(out) >> pid >> pgid >> sid;
	WB_CHECK(pid > 1 && pgid > 1 && pgid == sid && pgid != pid && sid != getsid(0));
	WB_CHECK(pgid > 1 && kill(pgid, 0) != 0 && errno == ESRCH);
	std::ifstream fds(out + ".fds");
	WB_CHECK(std::string(std::istreambuf_iterator<char>(fds), {}) == passed);
#if defined(__linux__)
	std::string label, mask;
	std::ifstream(out + ".mask") >> label >> mask;
	WB_CHECK(!mask.empty() && mask.find_first_not_of('0') == std::string::npos);
#endif
}

/* What this process closes is closed, whichever process watches (a client
 * would else not see its connection end for 2 s). */
WB_TEST(command_watch_keeps_no_descriptor) {
	for (Via via : kWays) {
		int fds[2];
		WB_CHECK(pipe2(fds, O_CLOEXEC) == 0);
		Run r("exec sleep 1.5", via);
		close(fds[1]);
		struct pollfd end = {.fd = fds[0], .events = POLLIN, .revents = 0};
		WB_CHECK(poll(&end, 1, 1000) == 1 && (end.revents & POLLHUP) != 0);
		close(fds[0]);
		WB_CHECK(r.ended() && r.told == 0);
	}
}

/* A callback may run another command. */
WB_TEST(command_watch_run_from_a_callback) {
	wb::CommandWatch w;
	int told = 0;
	w.run("exit 127", [&](const wb::CommandFailure &) {
		++told;
		for (int i = 0; i < 20; ++i)
			w.run("exit 127", [&](const wb::CommandFailure &) { ++told; });
	});
	for (auto until = Clock::now() + 10s; Clock::now() < until && (w.running() > 0 || told < 21);
			usleep(5000))
		w.reap();
	WB_CHECK(told == 21 && w.running() == 0);
	WB_CHECK(no_children_left());
}

WB_TEST(shown_program_never_its_arguments) {
	const std::pair<const char *, const char *> cases[] = {
		{"foot", "foot"}, {"  foot  ", "foot"}, {"foot -e secret", "foot …"},
		{"/opt/a/run --token=secret", "/opt/a/run …"}, {"\"/opt/My App/run\" x", "/opt/My App/run …"},
		{"TOKEN=secret foot", "foot"}, {"A=1 B='se cret' C=\"x y\" foot -x", "foot …"},
		{"foot&", "foot …"}, {"foot;bar", "foot …"},
		/* Not known for certain: nothing. */
		{"$TERMINAL -e x", ""}, {"TOKEN=$(cat secret file) foot", ""}, {"`which foot`", ""},
		{"TOKEN=se\\ cret foot", ""}, {"(foot secret)", ""}, {"'foot", ""}, {"", ""}, {"A=secret", ""},
		{"fo\x1bot", ""},
	};
	for (const auto &[command, shown] : cases) {
		if (wb::shown_program(command) != shown)
			std::fprintf(stderr, "  %s -> %s\n", command, wb::shown_program(command).c_str());
		WB_CHECK(wb::shown_program(command) == shown);
	}
	WB_CHECK(wb::shown_program(std::string(65, 'a')).empty());
}

WB_TEST(watched_script_waits_for_a_last_background_job) {
	for (const char *as_is : {"foot", "a & b", "a &&", "echo \\&", "a >&", "cat <<E\nx &", "&", ""})
		WB_CHECK(wb::watched_script(as_is) == as_is);
	for (const char *waited : {"a &", "a&", "a & b & \n"}) {
		const std::string script = wb::watched_script(waited);
		WB_CHECK(script.starts_with(std::string(waited) + "\n") && script.size() > std::string(waited).size() + 1);
	}
}

WB_TEST(failure_pacer) {
	wb::FailurePacer p;
	const wb::FailurePacer::Clock::time_point t{};
	WB_CHECK(p.allow("a", t));
	/* A key held: the same one once every kSame. */
	int told = 0;
	for (auto at = 40ms; at < 30s; at += 40ms)
		told += p.allow("a", t + at);
	WB_CHECK(told >= 8 && told <= 10);
	/* Many different ones: kBurst, then one as each is long enough ago. */
	wb::FailurePacer q;
	told = 0;
	for (int i = 0; i < 100; ++i)
		told += q.allow(std::to_string(i), t);
	WB_CHECK(told == static_cast<int>(wb::FailurePacer::kBurst));
	WB_CHECK(!q.allow("later", t + wb::FailurePacer::kSame));
	WB_CHECK(q.allow("later", t + wb::FailurePacer::kSame * wb::FailurePacer::kBurst));
}
