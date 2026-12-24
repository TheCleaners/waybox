/*
 * Commands the user started, watched for a failure to start
 * (command_watch.hpp).
 */
#include "waybox/command_watch.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#if defined(__linux__)
#include <sched.h>
#include <sys/syscall.h>
#endif

#include "waybox/contains.hpp"
#include "waybox/platform.hpp"
#include "waybox/unique_fd.hpp"

namespace wb {

namespace {

/* The signals a program gets from its own fault. */
bool is_crash(int sig) {
	switch (sig) {
	case SIGILL:
	case SIGTRAP:
	case SIGABRT:
	case SIGBUS:
	case SIGFPE:
	case SIGSEGV:
	case SIGSYS:
		return true;
	default:
		return false;
	}
}

/* ---- between fork and exec: only async-signal-safe calls ---- */

[[noreturn]] void exec_shell(const char *script) {
	/* The compositor blocks the signals it handles on its event loop: not
	 * passed on, or the program couldn't be ended normally. */
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, nullptr);
	execl("/bin/sh", "/bin/sh", "-c", script, static_cast<char *>(nullptr));
	_exit(127);
}

/* clone's plain system call, its flags first and its result as fork's (on
 * these two architectures it isn't). */
#if defined(SYS_clone) && !defined(__s390__) && !defined(__sparc__)
#define WB_PLAIN_CLONE 1
#endif

/* fork(), the child being this process's parent's; -1 where there's no such
 * thing, and the Helper does. */
pid_t fork_sibling() {
#if defined(__linux__) && defined(WB_PLAIN_CLONE)
	return static_cast<pid_t>(syscall(SYS_clone, CLONE_PARENT | SIGCHLD, 0, 0, 0, 0));
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__) || \
		defined(__NetBSD__) || defined(__OpenBSD__)
	return -1;
#else
	WB_PLATFORM_FALLBACK("a command's status is had through a helper process");
	return -1;
#endif
}

void close_all() {
#if defined(__FreeBSD__) || defined(__DragonFly__) || defined(__NetBSD__) || defined(__OpenBSD__)
	closefrom(0);
#elif defined(__linux__)
	const int fds = static_cast<int>(std::clamp(sysconf(_SC_OPEN_MAX), 256L, 65536L));
	for (int fd = 0; fd < fds; ++fd)
		close(fd);
#else
	WB_PLATFORM_FALLBACK("descriptors past 1023 stay open for 2 s in a command's helper");
	for (int fd = 0; fd < 1024; ++fd)
		close(fd);
#endif
}

/* The Helper: the command's status passed on as this process's own, or 0
 * once kRightAway has gone by. It holds none of the compositor's
 * descriptors meanwhile (a client's connection would stay open). */
[[noreturn]] void pass_on_status(pid_t child) {
	close_all();
	constexpr std::chrono::milliseconds kStep{20};
	for (auto waited = std::chrono::milliseconds{0}; waited < kRightAway; waited += kStep) {
		int status = 0;
		if (waitpid(child, &status, WNOHANG) == child)
			_exit(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
		struct timespec step = {0, std::chrono::nanoseconds(kStep).count()};
		nanosleep(&step, nullptr);
	}
	_exit(0);
}

/* The group's leader: starts the command in its session and group, says
 * what came of it (0: this process is the one to watch; the command's pid;
 * or -errno), and goes. */
[[noreturn]] void lead(const char *script, int say_to, CommandWatch::Via via) {
	setsid();
	pid_t child = via == CommandWatch::Via::Sibling ? fork_sibling() : -1;
	const bool sibling = child >= 0;
	if (!sibling)
		child = fork();
	if (child == 0)
		exec_shell(script);
	const int said = child < 0 ? -errno : sibling ? static_cast<int>(child) : 0;
	while (write(say_to, &said, sizeof said) < 0 && errno == EINTR) {
	}
	if (child < 0 || sibling)
		_exit(0);
	pass_on_status(child);
}

/* ---- in the compositor ---- */

void reap_now(pid_t pid) {
	while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
	}
}

}  // namespace

std::optional<CommandFailure> command_failure(int status, std::chrono::milliseconds ran) {
	using Kind = CommandFailure::Kind;
	if (ran >= kRightAway)
		return std::nullopt;
	if (WIFSIGNALED(status) && is_crash(WTERMSIG(status)))
		return CommandFailure{Kind::Crashed, WTERMSIG(status)};
	if (!WIFEXITED(status))
		return std::nullopt;
	const int code = WEXITSTATUS(status);
	if (code == 127)
		return CommandFailure{Kind::NotFound};
	if (code == 126)
		return CommandFailure{Kind::NotExecutable};
	if (code > 128 && is_crash(code - 128))
		return CommandFailure{Kind::Crashed, code - 128};
	return std::nullopt;
}

std::string shown_program(std::string_view command) {
	constexpr std::string_view kBlank = " \t\n";
	constexpr size_t kLongest = 64;
	auto name_char = [](char c, bool first) {
		return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				(!first && c >= '0' && c <= '9');
	};
	for (size_t at = 0;;) {
		at = command.find_first_not_of(kBlank, at);
		if (at == std::string_view::npos)
			return {};
		/* NAME=... before the program: a variable, passed over. */
		size_t n = at;
		while (n < command.size() && name_char(command[n], n == at))
			++n;
		const bool variable = n > at && n < command.size() && command[n] == '=';
		std::string word;
		char quote = 0;
		for (; at < command.size(); ++at) {
			const char c = command[at];
			if (quote != 0 && c == quote) {
				quote = 0;
			} else if (quote == 0 && (c == '\'' || c == '"')) {
				quote = c;
			} else if (quote != '\'' && (c == '$' || c == '`' || c == '\\')) {
				return {};  /* expanded: what it becomes isn't known */
			} else if (quote == 0 && (contains(kBlank, c) || contains(";&|<>()", c))) {
				break;
			} else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
				return {};
			} else {
				word += c;
			}
		}
		if (quote != 0)
			return {};
		if (variable)
			continue;
		if (word.empty() || word.size() > kLongest)
			return {};
		if (command.find_first_not_of(kBlank, at) != std::string_view::npos)
			word += " …";
		return word;
	}
}

std::string watched_script(std::string_view command) {
	std::string script(command);
	const size_t last = command.find_last_not_of(" \t\n");
	if (last == std::string_view::npos || last == 0 || command[last] != '&' ||
			contains("&|<>;\\", command[last - 1]) || contains(command, "<<"))  /* (it could be a here-document's text) */
		return script;
	/* (a line of its own: the "&" may be in a comment) */
	return script + "\n[ -z \"${!:-}\" ] || wait \"$!\"";
}

void CommandWatch::run(const std::string &command, Failed failed, Via via) {
	using Kind = CommandFailure::Kind;
	const std::string script = watched_script(command);
	int fds[2];
	if (pipe2(fds, O_CLOEXEC) != 0) {
		failed({Kind::NotStarted, errno});
		return;
	}
	UniqueFd hear{fds[0]}, say{fds[1]};
	const auto started = std::chrono::steady_clock::now();
	const pid_t leader = fork();
	if (leader == 0)
		lead(script.c_str(), say.get(), via);
	if (leader < 0) {
		failed({Kind::NotStarted, errno});
		return;
	}
	say.reset();
	/* (as short a wait as wb_spawn's for its own first child: a fork) */
	int said = -EIO;
	ssize_t got;
	do
		got = read(hear.get(), &said, sizeof said);
	while (got < 0 && errno == EINTR);
	if (got != static_cast<ssize_t>(sizeof said))
		said = -EIO;
	if (said == 0) {
		children_.push_back({leader, started, std::move(failed)});
		return;
	}
	reap_now(leader);
	if (said < 0)
		failed({Kind::NotStarted, -said});
	else
		children_.push_back({static_cast<pid_t>(said), started, std::move(failed)});
}

void CommandWatch::reap() {
	/* Told once the list is whole: a callback may run another command. */
	std::vector<std::pair<Failed, CommandFailure>> tell;
	const auto now = std::chrono::steady_clock::now();
	std::erase_if(children_, [&](Child &c) {
		int status = 0;
		const pid_t r = waitpid(c.pid, &status, WNOHANG);
		if (r == 0 || (r < 0 && errno == EINTR))
			return false;
		if (r == c.pid)
			if (auto f = command_failure(status, std::chrono::duration_cast<
					std::chrono::milliseconds>(now - c.started)))
				tell.emplace_back(std::move(c.failed), *f);
		return true;
	});
	for (auto &[failed, failure] : tell)
		failed(failure);
}

bool FailurePacer::allow(const std::string &what, Clock::time_point now) {
	while (!told_.empty() && now - told_.front().at >= same_ * kBurst)
		told_.pop_front();
	if (told_.size() >= kBurst || std::ranges::any_of(told_, [&](const Told &t) {
			return t.what == what && now - t.at < same_;
		}))
		return false;
	told_.push_back({what, now});
	return true;
}

}  // namespace wb
