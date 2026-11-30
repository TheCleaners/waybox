#ifndef WB_PROC_INFO_HPP
#define WB_PROC_INFO_HPP

/*
 * What a process is doing, for the stuck-window case (the agent tool
 * window_process): its state, what it's waiting on, its CPU time, threads
 * and children. Linux from /proc, FreeBSD and DragonFly from kinfo_proc;
 * on any other system it isn't known (include/waybox/platform.hpp).
 * Unit-tested on the test's own processes.
 */
#include <sys/types.h>

#include <string>
#include <vector>

#include "waybox/unique_fd.hpp"

namespace wb {

struct ProcChild {
	pid_t pid = 0;
	std::string name, state;
};

struct ProcInfo {
	bool found = false;
	pid_t pid = 0;
	uid_t uid = static_cast<uid_t>(-1);  /* whose it is */
	std::string name;
	/* running, sleeping, waiting (uninterruptible: on the disk, a mount,
	 * the kernel), stopped, zombie, idle, or unknown */
	std::string state;
	std::string waiting_on;  /* the kernel's name for it, where there is one */
	double cpu_seconds = 0;
	double started = 0;  /* when it started, on proc_clock()'s clock (seconds); 0 if unknown */
	long threads = 0;
	std::vector<ProcChild> children;
};

ProcInfo proc_info(pid_t pid);
/* Now, on the clock a process's start goes by (Linux's since boot,
 * FreeBSD's the wall clock), in seconds. */
double proc_clock();
/* Whether it started by `when` (proc_clock()), so it can be what began
 * then (a window's process); false if its start isn't known. */
bool proc_started_by(const ProcInfo &p, double when);
/* A handle on that process (Linux's pidfd): a signal through it goes to
 * that one, never to whatever has its pid later. None where the system
 * has no such handle, or it's gone. */
UniqueFd proc_handle(pid_t pid);
/* `sig` sent through it: false if it couldn't be (it ended). */
bool proc_handle_kill(int handle, int sig);

}  // namespace wb

#endif /* WB_PROC_INFO_HPP */
