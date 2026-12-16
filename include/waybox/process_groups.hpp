#pragma once

/*
 * Commands Waybox runs and may have to end as a whole (an agent's, at the
 * stop key): each in a process group of its own, ended as a group,
 * SIGTERM and then SIGKILL to what's left after a grace. Each group's
 * leader is kept unreaped (a zombie, once it has exited) until nothing
 * in its group runs, so the group's id can't be another's when it's
 * signalled. Leaders are looked at on SIGCHLD (reap()) and every few
 * seconds while any is kept. Only its own children are waited for.
 */
#include <sys/types.h>

#include <string>
#include <vector>

struct wl_event_loop;
struct wl_event_source;

namespace wb {

class ProcessGroups {
public:
	explicit ProcessGroups(struct wl_event_loop *loop);
	/* Every group ended, waited for a moment (Waybox exiting). */
	~ProcessGroups();
	ProcessGroups(const ProcessGroups &) = delete;
	ProcessGroups &operator=(const ProcessGroups &) = delete;

	/* `command` run by /bin/sh -c in a session of its own, the signals the
	 * compositor blocks unblocked: its leader's pid, or -1. */
	pid_t spawn(const std::string &command);
	/* Every group: SIGTERM now, SIGKILL after `grace_ms` to what's still
	 * running. Groups spawned after this aren't ended by it. */
	void end_all(int grace_ms = 3000);
	/* Leaders whose groups have ended: reaped (on SIGCHLD). */
	void reap();
	/* The groups kept: a leader running, or something it left running. */
	const std::vector<pid_t> &leaders() const { return leaders_; }

private:
	struct wl_event_loop *loop_;
	std::vector<pid_t> leaders_;
	std::vector<pid_t> ending_;  /* sent SIGTERM, SIGKILL due */
	struct wl_event_source *kill_timer_ = nullptr, *check_timer_ = nullptr;
	static int on_kill(void *data);
	static int on_check(void *data);
	void arm_check(int ms = 5000);
};

}  // namespace wb
