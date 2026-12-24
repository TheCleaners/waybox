#ifndef WB_COMMAND_WATCH_HPP
#define WB_COMMAND_WATCH_HPP

/*
 * Commands the user started (a menu item, a key, the mouse), watched for a
 * failure to start, so that a click or a key that did nothing says why.
 *
 * What counts as a failure is only what's certain, within kRightAway of the
 * start:
 *   - the command couldn't be started at all;
 *   - it ended with 127 or 126, the shell's own statuses for a command not
 *     found and one that can't be run;
 *   - it crashed: ended by a signal a program gets from its own fault
 *     (SIGSEGV, SIGABRT...), or with the status a shell gives for one (128
 *     and the signal's number).
 * Any other status isn't: a launcher that's cancelled exits 1 (rofi), as do
 * pkill and grep when they find nothing. Nor is a signal someone sends
 * (SIGTERM, SIGKILL, SIGINT...).
 *
 * The command inherits exactly what an unwatched one does (wb_spawn): its
 * environment, descriptors, an empty signal mask, and a session and process
 * group whose leader has gone. Only its parent differs: Waybox (reap(), on
 * SIGCHLD), not init. Nothing waits for it.
 */
#include <sys/types.h>

#include <chrono>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wb {

struct CommandFailure {
	enum class Kind {
		NotStarted,     /* `code`: errno */
		NotFound,       /* 127 */
		NotExecutable,  /* 126 */
		Crashed,        /* `code`: the signal */
	};
	Kind kind;
	int code = 0;
	bool operator==(const CommandFailure &) const = default;
};

constexpr std::chrono::milliseconds kRightAway{2000};

/* Whether a command that ended with `status` (waitpid's), having run for
 * `ran`, failed (see above). */
std::optional<CommandFailure> command_failure(int status, std::chrono::milliseconds ran);

/* The program a command starts with, to show: never its arguments, nor
 * variables set before it (either may hold a secret); " …" after it if
 * there's more. Empty if it can't be told for certain (an expansion, say). */
std::string shown_program(std::string_view command);

/* The script sh runs for `command`. One that ends in "&" is followed by a
 * wait for that last job: the shell, which nothing else waits for, then
 * ends with the job's status, not with 0 at once. */
std::string watched_script(std::string_view command);

class CommandWatch {
public:
	using Failed = std::function<void(const CommandFailure &)>;
	/* How a command becomes a child whose status can be had, though its
	 * process group's leader is another process that has gone: Sibling, made
	 * a child of this process by the leader (Linux); Helper, the leader
	 * stays for kRightAway and passes the status on. Sibling where it can. */
	enum class Via { Sibling, Helper };

	/* `command`, run by /bin/sh -c. `failed` is called from here (not
	 * started) or from reap(), at most once. */
	void run(const std::string &command, Failed failed, Via via = Via::Sibling);
	/* Those that have ended, reaped (on SIGCHLD). */
	void reap();
	/* Started and not reaped yet. */
	size_t running() const { return children_.size(); }

private:
	struct Child {
		pid_t pid;
		std::chrono::steady_clock::time_point started;
		Failed failed;
	};
	std::vector<Child> children_;
};

/* Which failures are told: the same one again within `same` isn't (a key
 * held down), and never more than kBurst within kBurst times that. */
class FailurePacer {
public:
	using Clock = std::chrono::steady_clock;
	static constexpr std::chrono::milliseconds kSame{3000};
	static constexpr size_t kBurst = 3;
	explicit FailurePacer(std::chrono::milliseconds same = kSame) : same_(same) {}
	bool allow(const std::string &what, Clock::time_point now);

private:
	struct Told {
		std::string what;
		Clock::time_point at;
	};
	std::chrono::milliseconds same_;
	std::deque<Told> told_;  /* within the last same_ * kBurst */
};

}  // namespace wb

#endif /* WB_COMMAND_WATCH_HPP */
