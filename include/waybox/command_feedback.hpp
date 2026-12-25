#ifndef WB_COMMAND_FEEDBACK_HPP
#define WB_COMMAND_FEEDBACK_HPP

/*
 * A notice when a command the user started fails to start: which action (a
 * menu item, a key, a mouse button), which program, and why. What counts
 * as a failure is command_watch.hpp's. Sent to the notification daemon;
 * without one, shown for a moment as Waybox's own on-screen display.
 *
 * The program is named, never its arguments: a notification may be kept
 * (a daemon's history), and they may hold a secret. Waybox's log has only
 * the kind of failure.
 */
#include <cstdint>
#include <memory>
#include <string>

#include "waybox/command_watch.hpp"

struct wb_server;

namespace wb {

class DesktopPopup;

class CommandFeedback {
public:
	explicit CommandFeedback(struct wb_server *server);
	~CommandFeedback();
	CommandFeedback(const CommandFeedback &) = delete;
	CommandFeedback &operator=(const CommandFeedback &) = delete;

	/* `command`, for the action the user knows as `action`. */
	void run(const std::string &command, const std::string &action);
	/* A notice of the compositor's own, shown and paced as a failure is. */
	void notice(const std::string &title, const std::string &body);
	/* SIGCHLD. */
	void reap() { watch_.reap(); }

private:
	void tell(const std::string &action, const std::string &program, const CommandFailure &f);
	void show(const std::string &text);

	struct wb_server *server_;
	CommandWatch watch_;
	FailurePacer pacer_;
	/* The last notice, updated in place when the same thing fails again. */
	std::string last_;
	uint64_t last_note_ = 0;
	std::unique_ptr<DesktopPopup> popup_;
};

/* While it lives, the actions run are the user's, started by `name`. */
class UserAction {
public:
	UserAction(struct wb_server *server, std::string name);
	~UserAction();
	UserAction(const UserAction &) = delete;
	UserAction &operator=(const UserAction &) = delete;

private:
	struct wb_server *server_;
	std::string before_;
};

/* "Super+E"; "Super+Middle button": as wbconf's key caps read. */
std::string key_action_name(uint32_t sym, uint32_t modifiers);
std::string mouse_action_name(uint32_t button, uint32_t modifiers);

}  // namespace wb

#endif /* WB_COMMAND_FEEDBACK_HPP */
