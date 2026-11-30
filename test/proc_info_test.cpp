#include "wb_test.hpp"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include "waybox/proc_info.hpp"

/* This test's own process, and a child of it that sleeps. */
WB_TEST(proc_info_of_this_process) {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__)
	pid_t child = fork();
	if (child == 0) {
		pause();
		_exit(0);
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	wb::ProcInfo me = wb::proc_info(getpid());
	WB_CHECK(me.found && me.pid == getpid() && !me.name.empty());
	WB_CHECK(me.uid == getuid());  /* (whose it is) */
	WB_CHECK(me.state == "running" || me.state == "sleeping");
	WB_CHECK(me.threads >= 1 && me.cpu_seconds >= 0);
	bool has = false;
	for (const wb::ProcChild &c : me.children)
		has |= c.pid == child && c.state == "sleeping";
	WB_CHECK(has);
	wb::ProcInfo kid = wb::proc_info(child);
	WB_CHECK(kid.found && kid.state == "sleeping");
	/* When each started, on proc_clock()'s clock: the child after this
	 * one, both before now. */
	double now = wb::proc_clock();
	WB_CHECK(me.started > 0 && me.started <= now + 0.02);
	WB_CHECK(kid.started >= me.started && kid.started <= now + 0.02);
	/* Started by a time: by now, yes; by before it began (a window older
	 * than the process its pid names now), no. */
	WB_CHECK(wb::proc_started_by(kid, now + 0.02));
	WB_CHECK(!wb::proc_started_by(kid, kid.started - 1));
	WB_CHECK(!wb::proc_started_by(wb::ProcInfo{}, now));
#if defined(__linux__)
	/* A handle on it: the signal goes through it; once it's gone, nothing. */
	wb::UniqueFd h = wb::proc_handle(child);
	WB_CHECK(static_cast<bool>(h));
	WB_CHECK(wb::proc_handle_kill(h.get(), SIGKILL));
	waitpid(child, nullptr, 0);
	WB_CHECK(!wb::proc_handle_kill(h.get(), SIGKILL));
#else
	kill(child, SIGKILL);
	waitpid(child, nullptr, 0);
#endif
	/* Gone: not found. */
	WB_CHECK(!wb::proc_info(child).found);
#endif
	WB_CHECK(!wb::proc_info(0).found && !wb::proc_info(-1).found);
}
