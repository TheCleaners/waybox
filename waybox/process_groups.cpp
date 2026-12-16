/*
 * Commands run in process groups of their own, ended as a whole
 * (process_groups.hpp).
 */
#include "waybox/process_groups.hpp"
#include "waybox/proc_group.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <ctime>
#include <sys/wait.h>
#include <unistd.h>

#include <wayland-server-core.h>

namespace wb {

namespace {

/* The leader (a child of ours, not reaped) has exited: looked at, left
 * unreaped. */
bool exited(pid_t pid) {
	siginfo_t si;
	memset(&si, 0, sizeof si);
	return waitid(P_PID, static_cast<id_t>(pid), &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == pid;
}

void reap_one(pid_t pid) {
	while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
	}
}

/* Exited, its group empty: reaped (its id free). */
bool done(pid_t pid) {
	if (!exited(pid) || group_has_others(pid, pid))
		return false;
	reap_one(pid);
	return true;
}

void signal_group(pid_t leader, int sig) {
	if (kill(-leader, sig) != 0)
		kill(leader, sig);
}

int64_t now_ms() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace

ProcessGroups::ProcessGroups(struct wl_event_loop *loop) : loop_(loop) {}

ProcessGroups::~ProcessGroups() {
	if (kill_timer_ != nullptr)
		wl_event_source_remove(kill_timer_);
	if (check_timer_ != nullptr)
		wl_event_source_remove(check_timer_);
	/* SIGTERM, up to 1.5 s for them to go, SIGKILL to what's left, and
	 * each leader reaped once exited (not waited on past 0.5 s more). */
	std::vector<pid_t> left = leaders_;
	for (pid_t l : left)
		signal_group(l, SIGTERM);
	for (int64_t until = now_ms() + 1500; !left.empty() && now_ms() < until;) {
		std::erase_if(left, done);
		if (!left.empty())
			usleep(20 * 1000);
	}
	for (pid_t l : left)
		signal_group(l, SIGKILL);
	for (int64_t until = now_ms() + 500; !left.empty() && now_ms() < until;) {
		std::erase_if(left, [](pid_t l) {
			if (!exited(l))
				return false;
			reap_one(l);
			return true;
		});
		if (!left.empty())
			usleep(20 * 1000);
	}
}

pid_t ProcessGroups::spawn(const std::string &command) {
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		setsid();
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, nullptr);
		execl("/bin/sh", "/bin/sh", "-c", command.c_str(), (char *) nullptr);
		_exit(127);
	}
	/* Its own group on this side of the fork too: an end before the
	 * child got to run must still reach it. */
	setpgid(pid, pid);
	leaders_.push_back(pid);
	arm_check();
	return pid;
}

void ProcessGroups::end_all(int grace_ms) {
	for (pid_t l : leaders_) {
		signal_group(l, SIGTERM);
		if (std::ranges::find(ending_, l) == ending_.end())
			ending_.push_back(l);
	}
	if (ending_.empty())
		return;
	if (kill_timer_ == nullptr)
		kill_timer_ = wl_event_loop_add_timer(loop_, on_kill, this);
	wl_event_source_timer_update(kill_timer_, std::max(1, grace_ms));
}

int ProcessGroups::on_kill(void *data) {
	auto *self = static_cast<ProcessGroups *>(data);
	/* (each still unreaped: its group's id still its own) */
	for (pid_t l : self->ending_)
		if (std::ranges::find(self->leaders_, l) != self->leaders_.end())
			signal_group(l, SIGKILL);
	self->ending_.clear();
	/* (reaped as they go: soon after, on SIGCHLD or the check) */
	wl_event_source_timer_update(self->kill_timer_, 0);
	self->arm_check(200);
	return 0;
}

void ProcessGroups::reap() {
	std::erase_if(leaders_, done);
	std::erase_if(ending_, [this](pid_t l) { return std::ranges::find(leaders_, l) == leaders_.end(); });
}

int ProcessGroups::on_check(void *data) {
	auto *self = static_cast<ProcessGroups *>(data);
	self->reap();
	self->arm_check();
	return 0;
}

/* While any group is kept: looked at again in a while (what a leader
 * left running isn't our child: no SIGCHLD when it ends). */
void ProcessGroups::arm_check(int ms) {
	if (leaders_.empty()) {
		if (check_timer_ != nullptr)
			wl_event_source_timer_update(check_timer_, 0);
		return;
	}
	if (check_timer_ == nullptr)
		check_timer_ = wl_event_loop_add_timer(loop_, on_check, this);
	wl_event_source_timer_update(check_timer_, ms);
}

}  // namespace wb
