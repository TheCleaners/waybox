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
	kill(child, SIGKILL);
	waitpid(child, nullptr, 0);
	/* Gone: not found. */
	WB_CHECK(!wb::proc_info(child).found);
#endif
	WB_CHECK(!wb::proc_info(0).found && !wb::proc_info(-1).found);
}
