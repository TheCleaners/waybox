#include "wb_test.hpp"

#include "waybox/proc_group.hpp"
#include "waybox/process_groups.hpp"

#include <csignal>
#include <ctime>
#include <memory>
#include <unistd.h>

#include <wayland-server-core.h>

namespace {

double now_ms() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* The group has a running process, or its leader isn't reaped yet. What
 * the leader started and left isn't ours to reap: ended, it stays a zombie
 * where init reaps none (a container), and kill(-pgid, 0) finds it. */
bool group_there(pid_t pgid) {
	return kill(pgid, 0) == 0 || wb::group_has_others(pgid, pgid);
}

/* The event loop run (reap() as SIGCHLD would) until `done` or `ms`. */
template <class F>
bool run_until(struct wl_event_loop *loop, wb::ProcessGroups &g, F done, double ms) {
	for (double until = now_ms() + ms; now_ms() < until;) {
		g.reap();
		if (done())
			return true;
		wl_event_loop_dispatch(loop, 20);
	}
	g.reap();
	return done();
}

struct Loop {
	struct wl_event_loop *loop = wl_event_loop_create();
	~Loop() { wl_event_loop_destroy(loop); }
};

}  // namespace

WB_TEST(process_groups_quick_command_reaped) {
	Loop l;
	wb::ProcessGroups g(l.loop);
	pid_t pid = g.spawn("true");
	WB_CHECK(pid > 0 && g.leaders().size() == 1);
	WB_CHECK(run_until(l.loop, g, [&] { return g.leaders().empty(); }, 3000));
	WB_CHECK(!group_there(pid));
}

WB_TEST(process_groups_end_the_whole_group) {
	Loop l;
	wb::ProcessGroups g(l.loop);
	/* What the command started ends with it. */
	pid_t pid = g.spawn("sleep 30 & sleep 30");
	usleep(100 * 1000);
	g.end_all(2000);
	WB_CHECK(run_until(l.loop, g, [&] { return g.leaders().empty(); }, 1500));
	WB_CHECK(!group_there(pid));
}

WB_TEST(process_groups_kill_after_grace) {
	Loop l;
	wb::ProcessGroups g(l.loop);
	/* SIGTERM ignored (by the shell and what it starts): SIGKILL after the
	 * grace, not before. */
	pid_t pid = g.spawn("trap '' TERM; sleep 30 & sleep 30");
	usleep(150 * 1000);
	double t0 = now_ms();
	g.end_all(400);
	WB_CHECK(!run_until(l.loop, g, [&] { return g.leaders().empty(); }, 250));
	WB_CHECK(group_there(pid));
	WB_CHECK(run_until(l.loop, g, [&] { return g.leaders().empty(); }, 3000));
	WB_CHECK(now_ms() - t0 >= 400 && !group_there(pid));
}

WB_TEST(process_groups_leader_kept_while_its_group_runs) {
	Loop l;
	wb::ProcessGroups g(l.loop);
	/* The leader exits, what it left runs: kept (unreaped, the group's id
	 * still its own), and ended with the rest. */
	pid_t pid = g.spawn("sleep 30 & exit 0");
	run_until(l.loop, g, [] { return false; }, 300);
	WB_CHECK(g.leaders().size() == 1 && group_there(pid));
	g.end_all(1000);
	WB_CHECK(run_until(l.loop, g, [&] { return g.leaders().empty(); }, 1500));
	WB_CHECK(!group_there(pid));
}

WB_TEST(process_groups_only_those_before_end_all) {
	Loop l;
	wb::ProcessGroups g(l.loop);
	pid_t old = g.spawn("trap '' TERM; sleep 30");
	usleep(100 * 1000);
	g.end_all(200);
	pid_t later = g.spawn("sleep 30");
	WB_CHECK(run_until(l.loop, g, [&] { return !group_there(old); }, 2000));
	WB_CHECK(group_there(later) && g.leaders().size() == 1 && g.leaders()[0] == later);
	g.end_all(200);
	WB_CHECK(run_until(l.loop, g, [&] { return g.leaders().empty(); }, 2000));
}

WB_TEST(process_groups_ended_with_it) {
	Loop l;
	pid_t pid;
	{
		auto g = std::make_unique<wb::ProcessGroups>(l.loop);
		pid = g->spawn("trap '' TERM; sleep 30 & sleep 30");
		usleep(100 * 1000);
	}
	WB_CHECK(!group_there(pid));
}
