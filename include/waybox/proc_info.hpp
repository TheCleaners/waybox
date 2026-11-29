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
	long threads = 0;
	std::vector<ProcChild> children;
};

ProcInfo proc_info(pid_t pid);

}  // namespace wb

#endif /* WB_PROC_INFO_HPP */
